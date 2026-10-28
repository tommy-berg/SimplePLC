#pragma once
// Online change and retentive memory by path, whatever form the variable table lists a variable in.
//
// The variable table lists small arrays element by element and large ones as one entry (and lowers the
// limit for a program that would otherwise list too many entries), so an array can change form between
// two programs: a structure that gains a member, an array that grows. What keeps a value is its path
// and its definition, not the form: these functions follow the image's type layouts (Image::types)
// from the program instance down to every element and member.
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vm/image.h"

namespace simpleplc::vm {

/// Where a path (MAIN.R[3].F) lies in an image: its layout, its offset from the program instance, the
/// function block types around it (outermost first, as VarEntry::typeSig names them) and its VarFlags.
struct Location {
    uint32_t node = 0;
    uint32_t offset = 0;  ///< from the program instance (Image::instanceOffset)
    std::string blocks;
    uint8_t flags = 0;
};

/// The place a path names (a variable, an element, a member, an array or a whole instance); none when
/// the image has no such place.
std::optional<Location> locate(const Image& image, std::string_view path);

/// The variable table entry the leaf at `path` has, or would have if the table listed it one by one
/// (an element inside an array listed as one entry): its offset in the data block, type, range, flags
/// and type signature. None when the path names no leaf. For a retained value stored as an ST literal:
/// convert it with st::literalBytes(image, *leaf, text) and write the bytes at leaf->offset.
std::optional<VarEntry> leafAt(const Image& image, std::string_view path);

/**
 * What an online change takes over from the program it replaces: every variable, element and member
 * that keeps its path and its definition (the same type, range and enumeration values, in the same
 * function block types), whether either table lists it one by one or as one entry; an enumeration
 * whose values changed goes over by name; CONSTANT values are never taken over. Its size follows the
 * types, not the arrays: an array becomes a loop.
 */
class TransferPlan {
public:
    bool empty() const { return ops_.empty(); }
    /// Its steps: as many as the types have parts, however large the arrays (an array is a loop).
    size_t steps() const { return ops_.size(); }

private:
    friend class Pairing;
    friend TransferPlan planTransfer(const Image&, const Image&, std::vector<std::string>*, size_t*);
    friend void applyTransfer(const TransferPlan&, const uint8_t*, uint8_t*);
    friend std::expected<uint64_t, std::string> restoreBytes(const Image&, uint8_t*, std::string_view, std::string_view,
                                                             std::span<const uint8_t>);
    struct Op {
        enum class Kind : uint8_t { Copy, Enum, Loop };
        Kind kind = Kind::Copy;
        uint32_t from = 0, to = 0;  ///< offsets from the current base
        uint32_t size = 0;          ///< Copy: bytes
        // Enum: the value's bytes on each side and the old → new value map
        uint8_t fromSize = 0, toSize = 0;
        bool fromSigned = false;
        uint32_t map = 0;
        // Loop: `count` times the ops up to `end`, the bases moving by the strides
        uint64_t count = 0;
        uint32_t fromStride = 0, toStride = 0;
        uint32_t end = 0;
    };
    std::vector<Op> ops_;
    std::vector<std::vector<std::pair<int64_t, int64_t>>> maps_;
    uint32_t fromBase_ = 0, toBase_ = 0;
};

/**
 * The plan for replacing `from` by `to`. `reset` gets the entries of `to`'s variable table (paths
 * without "__", tags left out) that start from their initial values, and for an entry listed as one
 * entry the parts of it that do (MAIN.R[1..1000].F17, MAIN.A[1001..2000]); a CONSTANT is in it when its
 * value changed. `kept` counts the entries kept whole. Not for the cycle path: it allocates.
 */
TransferPlan planTransfer(const Image& from, const Image& to, std::vector<std::string>* reset = nullptr,
                          size_t* kept = nullptr);

/// Applies a plan: `from` and `to` are the two programs' data blocks.
void applyTransfer(const TransferPlan& plan, const uint8_t* from, uint8_t* to);

/**
 * Retained bytes of the variable at `path`, stored with their type signature (VarEntry::typeSig of the
 * entry they came from), into `data` (`image`'s data block): every RETAIN element and member that keeps
 * its path and definition, whatever form `image` lists the variable in now. Returns how many leaves were
 * written; an error when the path does not exist, the signature cannot be read or does not describe the
 * bytes, the variable is in other function block types now, or nothing of it fits.
 */
std::expected<uint64_t, std::string> restoreBytes(const Image& image, uint8_t* data, std::string_view path,
                                                  std::string_view typeSig, std::span<const uint8_t> bytes);

}  // namespace simpleplc::vm
