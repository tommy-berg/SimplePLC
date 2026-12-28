#include "vm/transfer.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <unordered_map>

namespace simpleplc::vm {

namespace {

using Kind = TypeNode::Kind;
constexpr uint32_t kNone = UINT32_MAX;

uint32_t scalarSize(TypeKind k) {
    switch (k) {
        case TypeKind::Bool: case TypeKind::SInt: case TypeKind::USInt: case TypeKind::Byte: return 1;
        case TypeKind::Int: case TypeKind::UInt: case TypeKind::Word: return 2;
        case TypeKind::DInt: case TypeKind::UDInt: case TypeKind::DWord: case TypeKind::Real: return 4;
        case TypeKind::LInt: case TypeKind::ULInt: case TypeKind::LWord: case TypeKind::LReal:
        case TypeKind::Time: case TypeKind::LTime: return 8;
        default: return 0;
    }
}

/// The block types around the members of a block of type `block` that lies at `blocks`.
std::string inside(const std::string& blocks, const std::string& block) {
    return blocks.empty() ? block : blocks + "." + block;
}

std::string rangeText(int64_t lo, int64_t hi) { return lo == hi ? std::to_string(lo) : std::format("{}..{}", lo, hi); }

/// Members by name; an index for blocks with many of them (a block of 1000 outputs, 200 instances).
class Members {
public:
    explicit Members(const std::vector<TypeNode>& types) : types_(types) {}
    const TypeNode::Member* find(uint32_t node, std::string_view name) {
        const std::vector<TypeNode::Member>& members = types_[node].members;
        if (members.size() <= 8) {
            for (const TypeNode::Member& m : members) {
                if (m.name == name) return &m;
            }
            return nullptr;
        }
        auto& index = index_[node];
        if (index.empty()) {
            for (size_t i = 0; i < members.size(); i++) index.emplace(std::string_view(members[i].name), i);
        }
        auto it = index.find(name);
        return it == index.end() ? nullptr : &members[it->second];
    }

private:
    const std::vector<TypeNode>& types_;
    std::map<uint32_t, std::unordered_map<std::string_view, size_t>> index_;
};

bool parseInt(std::string_view s, size_t& i, int64_t& out) {
    bool negative = i < s.size() && s[i] == '-';
    if (negative) i++;
    if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
    uint64_t v = 0;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; i++) {
        uint64_t d = static_cast<uint64_t>(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10) return false;
        v = v * 10 + d;
    }
    if (v > (negative ? uint64_t{1} << 63 : static_cast<uint64_t>(INT64_MAX))) return false;
    out = negative ? static_cast<int64_t>(0 - v) : static_cast<int64_t>(v);
    return true;
}

std::optional<Location> locateIn(const Image& image, Members& members, std::string_view path) {
    const std::vector<TypeNode>& types = image.types;
    if (image.root >= types.size()) return std::nullopt;
    size_t i = path.find_first_of(".[");
    if (path.substr(0, i) != types[image.root].block) return std::nullopt;
    Location at;
    at.node = image.root;
    if (i == std::string_view::npos) return at;
    while (i < path.size()) {
        const TypeNode& n = types[at.node];
        if (path[i] == '.') {
            size_t j = path.find_first_of(".[", i + 1);
            if (j == std::string_view::npos) j = path.size();
            if (n.kind != Kind::Struct && n.kind != Kind::Block) return std::nullopt;
            const TypeNode::Member* m = members.find(at.node, path.substr(i + 1, j - i - 1));
            if (!m) return std::nullopt;
            if (n.kind == Kind::Block) at.blocks = inside(at.blocks, n.block);
            at.flags = static_cast<uint8_t>(at.flags | m->flags);
            at.offset += m->offset;
            at.node = m->node;
            i = j;
        } else if (path[i] == '[') {
            if (n.kind != Kind::Array) return std::nullopt;
            i++;
            uint64_t linear = 0;
            for (size_t d = 0; d < n.dims.size(); d++) {
                int64_t v = 0;
                if (!parseInt(path, i, v) || v < n.dims[d].low || v > n.dims[d].high) return std::nullopt;
                linear = linear * n.dims[d].count() + static_cast<uint64_t>(v - n.dims[d].low);
                if (d + 1 < n.dims.size()) {
                    if (i >= path.size() || path[i] != ',') return std::nullopt;
                    i++;
                }
            }
            if (i >= path.size() || path[i] != ']') return std::nullopt;
            i++;
            at.offset += static_cast<uint32_t>(linear * n.stride);  // within the array: verified layouts
            at.node = n.element;
        } else {
            return std::nullopt;
        }
    }
    return at;
}

}  // namespace

std::optional<Location> locate(const Image& image, std::string_view path) {
    Members members(image.types);
    return locateIn(image, members, path);
}

std::optional<VarEntry> leafAt(const Image& image, std::string_view path) {
    std::optional<Location> at = locate(image, path);
    if (!at) return std::nullopt;
    const TypeNode& n = image.types[at->node];
    if (n.kind != Kind::Scalar) return std::nullopt;
    VarEntry v;
    v.path = std::string(path);
    v.typeName = n.typeName;
    v.kind = n.scalar;
    v.offset = image.instanceOffset + at->offset;
    v.size = n.size;
    v.flags = at->flags;
    v.hasRange = n.hasRange;
    v.low = n.low;
    v.high = n.high;
    if (!at->blocks.empty()) v.typeSig = " IN " + at->blocks;  // as the table writes it for a leaf in blocks
    return v;
}

/// Two layouts side by side, `from` the old one and `to` the new: what of the old values the new
/// layout keeps (ops of a plan) and what it does not (descriptions for the reset list).
class Pairing {
public:
    using Op = TransferPlan::Op;
    using Maps = std::vector<std::vector<std::pair<int64_t, int64_t>>>;
    struct List {
        std::vector<Op> ops;
        size_t floor = 0;  // ops before this cannot be merged with (a loop's start or end)
    };

    Pairing(const std::vector<TypeNode>& from, const std::vector<TypeNode>& to, Maps& maps, bool retainOnly)
        : from_(from), to_(to), fromMembers_(from), maps_(maps), retainOnly_(retainOnly) {}

    /// Takes over what of old node `o` at `oOff` the new node `n` at `nOff` keeps; returns how many leaves.
    uint64_t pair(uint32_t o, uint32_t n, uint32_t oOff, uint32_t nOff, uint8_t oFlags, uint8_t nFlags, List& out) {
        if ((oFlags | nFlags) & kVarConstant) return 0;  // a CONSTANT has the new program's value
        const TypeNode& O = from_[o];
        const TypeNode& N = to_[n];
        if (O.kind != N.kind) return 0;
        const bool retained = !retainOnly_ || (nFlags & kVarRetain);
        if (retained && O.sig == N.sig && O.size == N.size && !O.constants && !N.constants) {
            copy(out, oOff, nOff, N.size);
            return leaves(n);
        }
        switch (N.kind) {
            case Kind::Scalar: {
                if (!retained) return 0;
                uint32_t map = 0;
                Same same = scalar(O, N, map);
                if (same == Same::No) return 0;
                if (same == Same::Yes) {
                    copy(out, oOff, nOff, N.size);
                } else {
                    Op e;
                    e.kind = Op::Kind::Enum;
                    e.from = oOff;
                    e.to = nOff;
                    e.fromSize = static_cast<uint8_t>(O.size);
                    e.toSize = static_cast<uint8_t>(N.size);
                    e.fromSigned = st::isSigned(static_cast<TypeKind>(O.scalar));
                    e.map = map;
                    out.ops.push_back(e);
                }
                return 1;
            }
            case Kind::Array: return array(O, N, oOff, nOff, oFlags, nFlags, out);
            case Kind::Struct:
            case Kind::Block: {
                if (N.kind == Kind::Block && O.block != N.block) return 0;  // another block type: starts afresh
                uint64_t kept = 0;
                for (const TypeNode::Member& nm : N.members) {
                    const TypeNode::Member* om = fromMembers_.find(o, nm.name);
                    if (!om) continue;
                    kept += pair(om->node, nm.node, oOff + om->offset, nOff + nm.offset, static_cast<uint8_t>(oFlags | om->flags),
                                 static_cast<uint8_t>(nFlags | nm.flags), out);
                }
                return kept;
            }
        }
        return 0;
    }

    /// What of new node `n` (at `path`) does not keep its value from old node `o` (kNone: no old one),
    /// in `out`, at most `cap` descriptions. `initial`: the two programs' initial values at the nodes,
    /// for constants (a CONSTANT is reported when its value changed).
    void describe(uint32_t o, uint32_t n, const uint8_t* oInit, const uint8_t* nInit, uint8_t oFlags, uint8_t nFlags,
                  const std::string& path, std::vector<std::string>& out, size_t cap) {
        if (out.size() >= cap) return;
        const TypeNode& N = to_[n];
        if (nFlags & kVarConstant) {
            uint32_t ignored = 0;
            bool same = o != kNone && (oFlags & kVarConstant) && from_[o].kind == N.kind && from_[o].sig == N.sig &&
                        (N.kind != Kind::Scalar || scalar(from_[o], N, ignored) == Same::Yes) && oInit && nInit &&
                        std::memcmp(oInit, nInit, N.size) == 0;
            if (!same) out.push_back(path);
            return;
        }
        if (o == kNone || (oFlags & kVarConstant)) {
            out.push_back(path);
            return;
        }
        const TypeNode& O = from_[o];
        if (O.kind != N.kind) {
            out.push_back(path);
            return;
        }
        if (O.sig == N.sig && O.size == N.size && !O.constants && !N.constants) return;  // all of it kept
        switch (N.kind) {
            case Kind::Scalar: {
                uint32_t ignored = 0;
                if (scalar(O, N, ignored) == Same::No) out.push_back(path);
                return;
            }
            case Kind::Array: {
                size_t dims = N.dims.size();
                if (O.dims.size() != dims) {
                    out.push_back(path);
                    return;
                }
                std::string overlap, fresh;
                bool whole = true;
                uint64_t oStep = O.stride, nStep = N.stride;
                std::vector<uint64_t> os(dims), ns(dims);
                for (size_t d = dims; d-- > 0;) {
                    os[d] = oStep;
                    ns[d] = nStep;
                    oStep *= O.dims[d].count();
                    nStep *= N.dims[d].count();
                }
                uint64_t oFirst = 0, nFirst = 0;
                for (size_t d = 0; d < dims; d++) {
                    int64_t lo = std::max(O.dims[d].low, N.dims[d].low), hi = std::min(O.dims[d].high, N.dims[d].high);
                    if (lo > hi) {
                        out.push_back(path);
                        return;
                    }
                    whole = whole && lo == N.dims[d].low && hi == N.dims[d].high;
                    overlap += (d ? "," : "") + rangeText(lo, hi);
                    fresh += (d ? "," : "") + rangeText(N.dims[d].low, N.dims[d].high);
                    oFirst += static_cast<uint64_t>(lo - O.dims[d].low) * os[d];
                    nFirst += static_cast<uint64_t>(lo - N.dims[d].low) * ns[d];
                }
                if (!whole) {
                    if (dims == 1) {  // the new elements before and after the old ones
                        if (N.dims[0].low < O.dims[0].low) out.push_back(std::format("{}[{}]", path, rangeText(N.dims[0].low, O.dims[0].low - 1)));
                        if (N.dims[0].high > O.dims[0].high) out.push_back(std::format("{}[{}]", path, rangeText(O.dims[0].high + 1, N.dims[0].high)));
                    } else {
                        out.push_back(std::format("{}[{}] outside [{}]", path, fresh, overlap));
                    }
                }
                describe(O.element, N.element, oInit ? oInit + oFirst : nullptr, nInit ? nInit + nFirst : nullptr, oFlags, nFlags,
                         std::format("{}[{}]", path, overlap), out, cap);
                return;
            }
            case Kind::Struct:
            case Kind::Block: {
                if (N.kind == Kind::Block && O.block != N.block) {
                    out.push_back(path);
                    return;
                }
                for (const TypeNode::Member& nm : N.members) {
                    if (nm.name.find("__") != std::string::npos) continue;  // the standard library's internals are not listed
                    const TypeNode::Member* om = fromMembers_.find(o, nm.name);
                    std::string at = path + "." + nm.name;
                    if (!om) {
                        out.push_back(at);
                    } else {
                        describe(om->node, nm.node, oInit ? oInit + om->offset : nullptr, nInit ? nInit + nm.offset : nullptr,
                                 static_cast<uint8_t>(oFlags | om->flags), static_cast<uint8_t>(nFlags | nm.flags), at, out, cap);
                    }
                    if (out.size() >= cap) return;
                }
                return;
            }
        }
    }

    /// Runs ops [begin, end) of a plan with `from` and `to` at their bases.
    static void run(const std::vector<Op>& ops, const Maps& maps, size_t begin, size_t end, const uint8_t* from, uint8_t* to) {
        for (size_t i = begin; i < end; i++) {
            const Op& op = ops[i];
            switch (op.kind) {
                case Op::Kind::Copy:
                    std::memcpy(to + op.to, from + op.from, op.size);
                    break;
                case Op::Kind::Enum: {
                    uint64_t bits = 0;
                    std::memcpy(&bits, from + op.from, std::min<size_t>(op.fromSize, 8));  // little-endian
                    if (op.fromSigned && op.fromSize < 8 && (bits >> (op.fromSize * 8 - 1)) & 1) bits |= ~((uint64_t{1} << (op.fromSize * 8)) - 1);
                    int64_t value = static_cast<int64_t>(bits);
                    for (const auto& [oldValue, newValue] : maps[op.map]) {
                        if (oldValue != value) continue;
                        uint64_t out = static_cast<uint64_t>(newValue);
                        std::memcpy(to + op.to, &out, std::min<size_t>(op.toSize, 8));
                        break;
                    }
                    break;
                }
                case Op::Kind::Loop:
                    for (uint64_t k = 0; k < op.count; k++) {
                        run(ops, maps, i + 1, op.end, from + op.from + k * op.fromStride, to + op.to + k * op.toStride);
                    }
                    i = op.end - 1;
                    break;
            }
        }
    }

private:
    enum class Same { Yes, ByName, No };

    /// Two leaves: the same definition (copied), an enumeration whose values changed (by name), or not.
    Same scalar(const TypeNode& O, const TypeNode& N, uint32_t& map) {
        if (O.scalar != N.scalar || O.size != N.size || O.hasRange != N.hasRange) return Same::No;
        if (O.hasRange && (O.low != N.low || O.high != N.high)) return Same::No;
        if (O.enumValues.empty() != N.enumValues.empty()) return Same::No;
        if (O.enumValues == N.enumValues) return Same::Yes;
        std::vector<std::pair<int64_t, int64_t>> values;
        for (const auto& [oldValue, oldName] : O.enumValues) {
            for (const auto& [newValue, newName] : N.enumValues) {
                if (oldName == newName) values.push_back({oldValue, newValue});
            }
        }
        if (values.size() != O.enumValues.size()) return Same::No;  // a value is gone: no meaning for it
        for (size_t i = 0; i < maps_.size(); i++) {
            if (maps_[i] == values) {
                map = static_cast<uint32_t>(i);
                return Same::ByName;
            }
        }
        map = static_cast<uint32_t>(maps_.size());
        maps_.push_back(std::move(values));
        return Same::ByName;
    }

    uint64_t leaves(uint32_t n) {
        auto known = leaves_.find(n);
        if (known != leaves_.end()) return known->second;
        const TypeNode& N = to_[n];
        uint64_t count = 0;
        switch (N.kind) {
            case Kind::Scalar: count = 1; break;
            case Kind::Array: {
                uint64_t elements = 1;
                for (const st::ArrayDim& d : N.dims) elements *= d.count();
                count = elements * leaves(N.element);
                break;
            }
            default:
                for (const TypeNode::Member& m : N.members) count += leaves(m.node);
        }
        leaves_[n] = count;
        return count;
    }

    void copy(List& out, uint32_t from, uint32_t to, uint32_t size) {
        if (size == 0) return;
        if (out.ops.size() > out.floor) {
            Op& last = out.ops.back();
            if (last.kind == Op::Kind::Copy && last.from + last.size == from && last.to + last.size == to) {
                last.size += size;
                return;
            }
        }
        Op c;
        c.from = from;
        c.to = to;
        c.size = size;
        out.ops.push_back(c);
    }

    /// Appends `body` (ops relative to its own base) at `from`, `to` of `out`'s base.
    static void appendShifted(List& out, const std::vector<Op>& body, uint32_t from, uint32_t to) {
        uint32_t base = static_cast<uint32_t>(out.ops.size());
        for (size_t i = 0; i < body.size(); i++) {
            Op op = body[i];
            if (op.kind == Op::Kind::Loop) op.end += base;
            out.ops.push_back(op);
        }
        // Only the top-level ops of the body are at its base; the ones inside its loops are at theirs
        for (size_t i = base; i < out.ops.size();) {
            Op& op = out.ops[i];
            op.from += from;
            op.to += to;
            i = op.kind == Op::Kind::Loop ? op.end : i + 1;
        }
        out.floor = out.ops.size();
    }

    uint64_t array(const TypeNode& O, const TypeNode& N, uint32_t oOff, uint32_t nOff, uint8_t oFlags, uint8_t nFlags, List& out) {
        const size_t dims = N.dims.size();
        if (O.dims.size() != dims) return 0;
        std::vector<int64_t> lo(dims), hi(dims);
        std::vector<uint64_t> os(dims), ns(dims);
        uint64_t oStep = O.stride, nStep = N.stride;
        for (size_t d = dims; d-- > 0;) {
            os[d] = oStep;
            ns[d] = nStep;
            oStep *= O.dims[d].count();
            nStep *= N.dims[d].count();
        }
        uint64_t oStart = oOff, nStart = nOff, total = 1;
        for (size_t d = 0; d < dims; d++) {
            lo[d] = std::max(O.dims[d].low, N.dims[d].low);
            hi[d] = std::min(O.dims[d].high, N.dims[d].high);
            if (lo[d] > hi[d]) return 0;  // no index in common
            oStart += static_cast<uint64_t>(lo[d] - O.dims[d].low) * os[d];
            nStart += static_cast<uint64_t>(lo[d] - N.dims[d].low) * ns[d];
            total *= static_cast<uint64_t>(hi[d] - lo[d]) + 1;
        }
        List body;
        uint64_t each = pair(O.element, N.element, 0, 0, oFlags, nFlags, body);
        if (body.ops.empty()) return 0;
        // A run of whole elements laid out alike is one copy; anything else a loop per dimension. The copy must cover
        // the whole element: a member after it keeps its initial value (new, another type, a constant), and one copy
        // over all elements would carry old bytes into it
        const bool run = body.ops.size() == 1 && body.ops[0].kind == Op::Kind::Copy && body.ops[0].from == 0 &&
                         body.ops[0].to == 0 && O.stride == N.stride && body.ops[0].size == to_[N.element].size;
        auto emit = [&](auto&& self, size_t d, uint64_t from, uint64_t to) -> void {
            const uint64_t count = static_cast<uint64_t>(hi[d] - lo[d]) + 1;
            const bool last = d + 1 == dims;
            if (last && run) {
                copy(out, static_cast<uint32_t>(from), static_cast<uint32_t>(to),
                     static_cast<uint32_t>((count - 1) * N.stride + body.ops[0].size));
                return;
            }
            if (count == 1) {
                if (last) appendShifted(out, body.ops, static_cast<uint32_t>(from), static_cast<uint32_t>(to));
                else self(self, d + 1, from, to);
                return;
            }
            Op loop;
            loop.kind = Op::Kind::Loop;
            loop.from = static_cast<uint32_t>(from);
            loop.to = static_cast<uint32_t>(to);
            loop.count = count;
            loop.fromStride = static_cast<uint32_t>(os[d]);
            loop.toStride = static_cast<uint32_t>(ns[d]);
            size_t at = out.ops.size();
            out.ops.push_back(loop);
            out.floor = out.ops.size();
            if (last) appendShifted(out, body.ops, 0, 0);
            else self(self, d + 1, 0, 0);
            out.ops[at].end = static_cast<uint32_t>(out.ops.size());
            out.floor = out.ops.size();
        };
        emit(emit, 0, oStart, nStart);
        return each * total;
    }

    const std::vector<TypeNode>& from_;
    const std::vector<TypeNode>& to_;
    Members fromMembers_;
    Maps& maps_;
    bool retainOnly_;
    std::map<uint32_t, uint64_t> leaves_;
};

TransferPlan planTransfer(const Image& from, const Image& to, std::vector<std::string>* reset, size_t* kept) {
    TransferPlan plan;
    plan.fromBase_ = from.instanceOffset;
    plan.toBase_ = to.instanceOffset;
    if (kept) *kept = 0;
    if (from.root >= from.types.size() || to.root >= to.types.size()) return plan;
    Pairing pairing(from.types, to.types, plan.maps_, false);
    Pairing::List list;
    pairing.pair(from.root, to.root, 0, 0, 0, 0, list);
    plan.ops_ = std::move(list.ops);
    if (!reset && !kept) return plan;
    // The report follows the new table: an entry kept whole is counted, any other is named, and for an
    // entry listed as one, the parts of it that start afresh
    Members fromMembers(from.types), toMembers(to.types);
    Pairing::Maps scratchMaps;  // a dry run per entry: does it keep anything at all?
    Pairing dryRun(from.types, to.types, scratchMaps, false);
    constexpr size_t kCap = 16;
    for (const VarEntry& v : to.vars) {
        if ((v.flags & kVarExternal) || v.path.find("__") != std::string::npos) continue;
        std::optional<Location> n = locateIn(to, toMembers, v.path);
        if (!n) {
            if (reset) reset->push_back(v.path);
            continue;
        }
        std::optional<Location> o = locateIn(from, fromMembers, v.path);
        uint32_t oldNode = o && o->blocks == n->blocks ? o->node : kNone;
        const uint8_t* oInit = o && from.instanceOffset + o->offset < from.initialData.size()
                                   ? from.initialData.data() + from.instanceOffset + o->offset : nullptr;
        const uint8_t* nInit = to.instanceOffset + n->offset < to.initialData.size()
                                   ? to.initialData.data() + to.instanceOffset + n->offset : nullptr;
        std::vector<std::string> what;
        pairing.describe(oldNode, n->node, oInit, nInit, o ? o->flags : 0, n->flags, v.path, what, kCap);
        if (what.empty()) {
            if (kept && !(v.flags & kVarConstant)) ++*kept;
        } else if (reset) {
            // Nothing of it kept: the entry itself is named, not its parts
            Pairing::List ignored;
            if (oldNode == kNone || dryRun.pair(oldNode, n->node, 0, 0, o->flags, n->flags, ignored) == 0) what = {v.path};
            if (what.size() >= kCap) what.back() = std::format("{} (more of it)", v.path);
            reset->insert(reset->end(), what.begin(), what.end());
        }
    }
    return plan;
}

void applyTransfer(const TransferPlan& plan, const uint8_t* from, uint8_t* to) {
    Pairing::run(plan.ops_, plan.maps_, 0, plan.ops_.size(), from + plan.fromBase_, to + plan.toBase_);
}

// ── Type signatures read back (the layout of retained bytes) ──

namespace {

/// Reads what codegen's typeSignature writes into layouts, checking that every part lies within its
/// whole (the text comes from a file).
class SigReader {
public:
    SigReader(std::string_view text, std::vector<TypeNode>& out) : s_(text), out_(out) {}

    std::optional<uint32_t> read() {
        std::optional<uint32_t> n = node(0);
        if (!n || i_ != s_.size()) return std::nullopt;
        return n;
    }

private:
    bool take(std::string_view word) {
        if (s_.substr(i_, word.size()) != word) return false;
        i_ += word.size();
        return true;
    }
    std::string_view ident() {
        size_t start = i_;
        while (i_ < s_.size() && ((s_[i_] >= 'A' && s_[i_] <= 'Z') || (s_[i_] >= '0' && s_[i_] <= '9') || s_[i_] == '_')) i_++;
        return s_.substr(start, i_ - start);
    }
    bool number(int64_t& v) { return parseInt(s_, i_, v); }
    bool unsignedNumber(uint64_t& v, uint64_t max) {
        int64_t x = 0;
        if (i_ < s_.size() && s_[i_] == '-') return false;
        if (!number(x) || static_cast<uint64_t>(x) > max) return false;
        v = static_cast<uint64_t>(x);
        return true;
    }
    static std::optional<TypeKind> elementary(std::string_view name) {
        for (int k = static_cast<int>(TypeKind::Bool); k <= static_cast<int>(TypeKind::LTime); k++) {
            if (st::elementaryName(static_cast<TypeKind>(k)) == name) return static_cast<TypeKind>(k);
        }
        return std::nullopt;
    }
    uint32_t push(TypeNode n, size_t start) {
        n.sig = std::string(s_.substr(start, i_ - start));
        out_.push_back(std::move(n));
        return static_cast<uint32_t>(out_.size() - 1);
    }

    std::optional<uint32_t> node(int depth) {
        if (depth > 64) return std::nullopt;
        const size_t start = i_;
        TypeNode n;
        constexpr uint64_t kMax = uint64_t{64} << 20;
        if (take("ARRAY[")) {
            n.kind = Kind::Array;
            uint64_t count = 1;
            do {
                st::ArrayDim d;
                if (!number(d.low) || !take("..") || !number(d.high) || d.low > d.high || n.dims.size() >= 8) return std::nullopt;
                count *= d.count();
                if (d.count() > kMax || count > kMax) return std::nullopt;
                n.dims.push_back(d);
            } while (take(","));
            uint64_t stride = 0;
            if (!take("]*") || !unsignedNumber(stride, kMax) || !take(" OF ")) return std::nullopt;
            std::optional<uint32_t> element = node(depth + 1);
            if (!element || stride < out_[*element].size || count * stride > kMax) return std::nullopt;
            n.element = *element;
            n.stride = static_cast<uint32_t>(stride);
            n.size = static_cast<uint32_t>(count * stride);
            n.constants = out_[*element].constants;
            return push(std::move(n), start);
        }
        if (take("STRING[")) {
            uint64_t capacity = 0;
            if (!unsignedNumber(capacity, 65535) || capacity == 0 || !take("]")) return std::nullopt;
            n.scalar = static_cast<uint8_t>(TypeKind::String);
            n.size = static_cast<uint32_t>(capacity + 2);
            return push(std::move(n), start);
        }
        if (take("ENUM ")) {
            std::optional<TypeKind> base = elementary(ident());
            if (!base || !st::isInteger(*base) || !take("(")) return std::nullopt;
            n.scalar = static_cast<uint8_t>(*base);
            n.size = scalarSize(*base);
            while (!take(")")) {
                std::string_view name = ident();
                int64_t value = 0;
                if (name.empty() || !take("=") || !number(value) || !take(";")) return std::nullopt;
                n.enumValues.push_back({value, std::string(name)});
            }
            return push(std::move(n), start);
        }
        bool isStruct = take("STRUCT/");
        std::string_view name = isStruct ? std::string_view("STRUCT") : ident();
        if (name.empty()) return std::nullopt;
        if (!isStruct) {
            if (std::optional<TypeKind> k = elementary(name)) {
                n.scalar = static_cast<uint8_t>(*k);
                n.size = scalarSize(*k);
                if (take("(")) {  // a subrange
                    if (!st::isInteger(*k) || !number(n.low) || !take("..") || !number(n.high) || !take(")") || n.low > n.high) return std::nullopt;
                    n.hasRange = true;
                }
                return push(std::move(n), start);
            }
            if (!take("/")) return std::nullopt;
            n.block = std::string(name);
        }
        n.kind = isStruct ? Kind::Struct : Kind::Block;
        uint64_t size = 0;
        if (!unsignedNumber(size, kMax) || !take("(")) return std::nullopt;
        n.size = static_cast<uint32_t>(size);
        while (!take(")")) {
            TypeNode::Member m;
            m.name = std::string(ident());
            if (m.name.empty() || !take(":")) return std::nullopt;
            bool reference = !isStruct && s_.substr(i_, 4) == "REF@";  // a VAR_IN_OUT's reference: not a value
            if (reference) i_ += 3;
            std::optional<uint32_t> member;
            if (!reference && !(member = node(depth + 1))) return std::nullopt;
            uint64_t offset = 0;
            if (!take("@") || !unsignedNumber(offset, kMax)) return std::nullopt;
            uint64_t memberSize = reference ? 4 : out_[*member].size;
            if (offset + memberSize > size) return std::nullopt;
            while (!isStruct && i_ < s_.size() && s_[i_] != ';') {
                char f = s_[i_++];
                m.flags = static_cast<uint8_t>(m.flags | (f == 'R' ? kVarRetain : f == 'C' ? kVarConstant : f == 'I' ? kVarInput
                                                          : f == 'O' ? kVarOutput : 0));
                if (f != 'R' && f != 'C' && f != 'I' && f != 'O') return std::nullopt;
            }
            if (!take(";")) return std::nullopt;
            if (reference) continue;
            m.node = *member;
            m.offset = static_cast<uint32_t>(offset);
            n.constants = n.constants || (m.flags & kVarConstant) || out_[*member].constants;
            n.members.push_back(std::move(m));
        }
        return push(std::move(n), start);
    }

    std::string_view s_;
    size_t i_ = 0;
    std::vector<TypeNode>& out_;
};

}  // namespace

std::expected<uint64_t, std::string> restoreBytes(const Image& image, uint8_t* data, std::string_view path,
                                                  std::string_view typeSig, std::span<const uint8_t> bytes) {
    std::optional<Location> at = locate(image, path);
    if (!at) return std::unexpected(std::format("{}: there is no such variable now", path));
    // The signature, and the function block types around the variable after " IN "
    std::string_view sig = typeSig, blocks;
    if (size_t in = typeSig.find(" IN "); in != std::string_view::npos) {
        sig = typeSig.substr(0, in);
        blocks = typeSig.substr(in + 4);
    }
    if (blocks != at->blocks) return std::unexpected(std::format("{}: it is in other function block types now", path));
    std::vector<TypeNode> stored;
    std::optional<uint32_t> old = SigReader(sig, stored).read();
    if (!old) return std::unexpected(std::format("{}: the stored type cannot be read", path));
    if (stored[*old].size != bytes.size()) return std::unexpected(std::format("{}: the stored bytes do not fit the stored type", path));
    TransferPlan plan;
    Pairing pairing(stored, image.types, plan.maps_, true);
    Pairing::List list;
    // The stored value was retained as a whole: its parts are RETAIN wherever the program keeps them so
    uint64_t kept = pairing.pair(*old, at->node, 0, 0, kVarRetain, at->flags, list);
    if (kept == 0) return std::unexpected(std::format("{}: nothing of it is a RETAIN variable of the same definition now", path));
    Pairing::run(list.ops, plan.maps_, 0, list.ops.size(), bytes.data(), data + image.instanceOffset + at->offset);
    return kept;
}

}  // namespace simpleplc::vm
