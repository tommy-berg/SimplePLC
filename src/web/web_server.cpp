#include "web/web_server.h"

#include <algorithm>
#include <charconv>
#include <climits>
#include <condition_variable>
#include <format>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <regex>

#include <httplib.h>

#include "app/device_info.h"
#include "app/embedded.h"
#include "app/log.h"
#include "app/version.h"
#include "net/socket.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <unistd.h>
#endif

namespace simpleplc::web {
namespace {

using httplib::Request;
using httplib::Response;

constexpr int kMaxStreams = 32;
/// How often a live stream re-checks its credentials.
constexpr auto kReauthorize = std::chrono::seconds(2);
constexpr const char* kSessionCookie = "simpleplc_session";

void sendJson(Response& res, int status, const json& body) {
    res.status = status;
    res.set_content(dumpJson(body), "application/json");
}

void sendError(Response& res, const ApiError& e) {
    json error = {{"code", e.code}, {"message", e.what()}};
    if (!e.details.is_null()) error["details"] = e.details;
    if (e.retryAfterS > 0) res.set_header("Retry-After", std::to_string(e.retryAfterS));
    sendJson(res, e.status, {{"error", error}});
}

/// A 429 that says how long to wait, in the message and as Retry-After.
ApiError tooManyAttempts(const std::string& message, int64_t waitS) {
    ApiError e(429, "too_many_attempts", message);
    e.retryAfterS = std::max<int64_t>(1, waitS);
    return e;
}

/// The media type of a request's body: what Content-Type says before any parameter, in lower case (RFC 9110
/// 8.3.1: type and subtype are case-insensitive), so Application/JSON is JSON.
std::string mediaType(const Request& req) {
    std::string type = req.get_header_value("Content-Type");
    type = type.substr(0, type.find(';'));
    size_t start = type.find_first_not_of(" \t");
    size_t end = type.find_last_not_of(" \t");
    type = start == std::string::npos ? std::string() : type.substr(start, end - start + 1);
    for (char& c : type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return type;
}

json body(const Request& req) {
    if (req.body.empty()) return json::object();
    json j = parseJson(req.body);
    if (j.is_discarded()) {
        throw ApiError(400, "bad_request", std::format("the request body is not valid JSON (or nested deeper than {})", kMaxJsonDepth));
    }
    return j;
}

/// Program source from a request: plain text, or JSON {"source": "..."}.
std::string sourceFrom(const Request& req) {
    // A form (curl -d or -F) is not the program: its body is field=value pairs or MIME parts, and curl -d
    // also drops the line ends. Saving it would replace a working program with something else
    std::string type = mediaType(req);
    for (const char* form : {"application/x-www-form-urlencoded", "multipart/"}) {
        if (type.starts_with(form)) {
            throw ApiError(415, "unsupported_media_type",
                           std::format("a program is sent as text/plain or as JSON {{\"source\": \"...\"}}, not as {} "
                                       "(with curl: --data-binary @main.st -H 'Content-Type: text/plain')", type));
        }
    }
    if (type == "application/json") {
        json j = body(req);
        if (!j.is_object() || !j.contains("source") || !j["source"].is_string()) {
            throw ApiError(400, "bad_request", "send the Structured Text as text/plain or as {\"source\": \"...\"}");
        }
        return j["source"].get<std::string>();
    }
    return req.body;
}

/// If-Match: "<sha256>" of a program save; none for a missing header or "*".
std::optional<std::string> ifMatch(const Request& req) {
    std::string value = req.get_header_value("If-Match");
    if (value.starts_with("W/")) value = value.substr(2);
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
    if (value.empty() || value == "*") return std::nullopt;
    return value;
}

std::string cookieValue(const Request& req, const std::string& name) {
    std::string cookies = req.get_header_value("Cookie");
    size_t pos = 0;
    while (pos < cookies.size()) {
        size_t end = cookies.find(';', pos);
        if (end == std::string::npos) end = cookies.size();
        std::string part = cookies.substr(pos, end - pos);
        size_t start = part.find_first_not_of(' ');
        if (start != std::string::npos) part = part.substr(start);
        if (part.starts_with(name + "=")) return part.substr(name.size() + 1);
        pos = end + 1;
    }
    return {};
}

void setSessionCookie(Response& res, const std::string& session, bool clear = false) {
    res.set_header("Set-Cookie", clear ? std::format("{}=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0", kSessionCookie)
                                       : std::format("{}={}; Path=/; HttpOnly; SameSite=Strict; Max-Age=604800",
                                                     kSessionCookie, session));
}

std::string param(const Request& req, const char* name, std::string fallback = {}) {
    return req.has_param(name) ? req.get_param_value(name) : fallback;
}

/// A sequence number from the query (log records count with 64 bits); 400 for anything but digits.
uint64_t seqParam(const Request& req, const char* name) {
    if (!req.has_param(name)) return 0;
    std::string text = req.get_param_value(name);
    uint64_t value = 0;
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || ec != std::errc() || end != text.data() + text.size()) {
        throw ApiError(400, "bad_request", std::format("query parameter '{}' must be a log record's sequence number: a whole number from 0 "
                                                       "to {} (last_seq of an earlier answer); got '{}'", name, std::numeric_limits<uint64_t>::max(), text));
    }
    return value;
}

int intParam(const Request& req, const char* name, int fallback, int min = INT_MIN, int max = INT_MAX) {
    if (!req.has_param(name)) return fallback;
    std::string text = req.get_param_value(name);
    int value = 0;
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || end != text.data() + text.size() || text.empty() || value < min || value > max) {
        throw ApiError(400, "bad_request", min == INT_MIN ? std::format("query parameter '{}' must be a whole number", name)
                                                          : std::format("query parameter '{}' must be a whole number from {} to {}", name, min, max));
    }
    return value;
}

bool boolParam(const Request& req, const char* name, bool fallback) {
    if (!req.has_param(name)) return fallback;
    std::string v = req.get_param_value(name);
    return v == "1" || v == "true" || v == "yes";
}

/// The bearer token of an Authorization header; the scheme's case does not matter (RFC 9110 11.1).
/// A name from the on-behalf header, fit for an event: printable, at most 64 bytes, never empty.
std::string onBehalfName(const std::string& value) {
    std::string out;
    for (char c : value) {
        if (out.size() >= 64) break;
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) out += c;
    }
    return out.empty() ? std::string("?") : out;
}

std::optional<std::string> bearerToken(const Request& req) {
    std::string value = req.get_header_value("Authorization");
    if (value.size() < 7) return std::nullopt;
    std::string scheme = value.substr(0, 7);
    for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (scheme != "bearer ") return std::nullopt;
    size_t start = value.find_first_not_of(' ', 7);
    return start == std::string::npos ? std::string() : value.substr(start);
}

/// A PLC answer with its configuration's version also as the ETag, for If-Match.
json withVersion(Response& res, json plc) {
    if (plc.is_object() && plc.contains("config_version") && plc["config_version"].is_number_unsigned()) {
        res.set_header("ETag", std::format("\"{}\"", plc["config_version"].get<uint64_t>()));
    }
    return plc;
}

/// Conditions of a configuration change: If-Match: "<config_version>" (from GET .../plcs/:id), ?force=1, ?create=1.
ChangeOptions changeOptions(const Request& req) {
    ChangeOptions options;
    options.force = boolParam(req, "force", false);    // apply a tag change that stops a running program
    options.create = boolParam(req, "create", false);  // a task may name a new program (empty template)
    if (!req.has_header("If-Match")) return options;
    std::string value = req.get_header_value("If-Match");
    if (value == "*") return options;  // any current version
    std::string_view v = value;
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    uint64_t version = 0;
    auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), version);
    if (ec != std::errc() || end != v.data() + v.size() || v.empty()) {
        throw ApiError(400, "bad_request", std::format("If-Match must be the configuration's version from GET /api/v1/plcs/<id> "
                                                       "(config_version), e.g. If-Match: \"12\"; got {}", value));
    }
    options.ifVersion = version;
    return options;
}

/// GET /plcs/:id/events: the list of events instead of the live stream, asked for with ?limit= or with an
/// Accept that names JSON but not event streams (a browser's EventSource sends Accept: text/event-stream).
bool wantsEventList(const Request& req) {
    std::string accept = req.get_header_value("Accept");
    if (accept.find("text/event-stream") != std::string::npos) return false;
    return req.has_param("limit") || accept.find("application/json") != std::string::npos;
}

/// A fleet operation's answer, or its failure as an API error.
json fleetCall(std::expected<json, Fleet::Failure> result) {
    if (!result) {
        ApiError error(result.error().status, result.error().code, result.error().message);
        error.retryAfterS = result.error().status == 429 ? std::max<int64_t>(1, result.error().retryAfterS) : 0;
        throw error;
    }
    return *result;
}

std::string contentType(std::string_view path) {
    static const std::map<std::string, std::string, std::less<>> types = {
        {".html", "text/html; charset=utf-8"},  {".js", "text/javascript; charset=utf-8"},
        {".css", "text/css; charset=utf-8"},    {".svg", "image/svg+xml"},
        {".png", "image/png"},                  {".ico", "image/x-icon"},
        {".json", "application/json"},          {".md", "text/markdown; charset=utf-8"},
        {".woff2", "font/woff2"},               {".txt", "text/plain; charset=utf-8"}};
    size_t dot = path.rfind('.');
    if (dot != std::string_view::npos) {
        if (auto it = types.find(path.substr(dot)); it != types.end()) return it->second;
    }
    return "application/octet-stream";
}

std::string sseEvent(const char* name, const json& data) {
    return std::format("event: {}\ndata: {}\n\n", name, dumpJson(data));
}

/// Sleeps up to `ms` in short steps so shutdown is not delayed.
void nap(const std::atomic<bool>& stopping, int ms) {
    for (int waited = 0; waited < ms && !stopping; waited += 20) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

}  // namespace

// ───────────────────────────── admitting connections ─────────────────────────────

namespace {

using SteadyClock = std::chrono::steady_clock;

/// Bytes of a waiting connection looked at for the end of its headers; a longer head goes to a worker, which
/// refuses it (400: a header line of more than 8 KB) or reads it within the body's deadline.
constexpr size_t kPeekBytes = 16 * 1024;
/// A waiting connection that sent part of its headers is looked at again after this, not at every byte.
constexpr auto kPeekInterval = std::chrono::milliseconds(50);

/// A connection that is closed after an answer is kept this long to read what the client still sends: closing
/// a socket with unread bytes makes the system reset it, and the client may lose the answer.
constexpr auto kLinger = std::chrono::seconds(2);
/// How long an answer in progress may take once the server stops; then its connection is shut down.
constexpr auto kStopGrace = std::chrono::seconds(1);
/// Connections being closed that way at once; more are closed at once.
constexpr size_t kMaxLingering = 256;

/// The answer to a connection that is refused before any worker reads it.
std::string refusal(int status, const char* reason, const std::string& code, const std::string& message) {
    std::string body = dumpJson({{"error", {{"code", code}, {"message", message}}}});
    return std::format("HTTP/1.1 {} {}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n"
                       "{}\r\n{}", status, reason, body.size(), status == 503 ? "Retry-After: 2\r\n" : "", body);
}

/// Reads what a socket holds now without waiting; false when the client closed it (or it broke).
bool drainNow(socket_t sock) {
    char buf[4096];
    for (int i = 0; i < 64; i++) {  // at most 256 KB per call: the gate has other connections to look after
        auto n = httplib::detail::read_socket(sock, buf, sizeof(buf), 0);
        if (n == 0) return false;
        if (n < 0) return net::isWouldBlock(net::lastError());
    }
    return true;
}

/// Whether a socket has bytes (or its end) to read now.
bool readableNow(socket_t sock) {
    net::PollFd fd{sock, POLLIN, 0};
    return net::poll(&fd, 1, 0) > 0;
}

/// Whether `head` holds a request line and headers up to the empty line that ends them.
bool headersComplete(std::string_view head) {
    return head.find("\r\n\r\n") != std::string_view::npos || head.find("\n\n") != std::string_view::npos;
}

}  // namespace

/**
 * cpp-httplib's server with a gate in front of its workers. A worker used to wait for each connection's request
 * (30 s per read, so a client sending a byte every few seconds held it for good, and an idle kept-alive one for
 * 5 s): 70 slow clients took all 64 and the panel was gone. Here the accepting thread hands every connection to
 * one gate thread, which waits (poll) until the request line and headers are complete, then gives it to a worker;
 * after an answer, a kept-alive connection goes back to the gate. ConnectionLimits says how long and how many.
 */
class GuardedServer final : public httplib::Server {
public:
    explicit GuardedServer(const ConnectionLimits& limits);
    ~GuardedServer() override;
    GuardedServer(const GuardedServer&) = delete;
    GuardedServer& operator=(const GuardedServer&) = delete;

    /// A route's handler starts: the request is read. Its connection no longer counts against the limits of
    /// connections still arriving, and has no deadline (a live stream lasts while someone watches).
    static void handling();

    /// The gate's end, when the server stops: the connections it holds are closed, reads in progress end, answers
    /// in progress get kStopGrace to be sent, and the workers are waited for.
    void shutdownGate();

private:
    /// A connection the gate holds: waiting for its request, or complete and waiting for a worker.
    struct Waiting {
        socket_t sock;
        std::string address;
        int port = 0;
        std::string localAddress;
        int localPort = 0;
        SteadyClock::time_point deadline;
        SteadyClock::time_point nextPeek;
        size_t seen = 0;     // bytes of its request seen so far
        bool ready = false;  // the headers are complete
        size_t served = 0;   // requests answered on it before
        uint64_t id = 0;     // which one this is, while the gate polls without the lock
    };
    /// A connection being closed after its answer (see kLinger).
    struct Lingering {
        socket_t sock;
        SteadyClock::time_point until;
    };
    /// A connection a worker serves.
    struct Serving {
        GuardedServer* server;
        Waiting connection;
        SteadyClock::time_point deadline;  // for its handler to start
        bool handling = false;             // guarded by mutex_
        bool ended = false;                // the watchdog shut it down
    };

    /// Called on the accepting thread for each new connection (the task queue runs it there at once).
    bool process_and_close_socket(socket_t sock) override;
    void startGate();
    void gateLoop();
    void serve(std::shared_ptr<Serving> serving);
    /// Takes a waiting connection into the gate, or refuses it; caller holds mutex_. When a limit is reached, the
    /// oldest waiting connection that has sent nothing makes room: idle sockets never keep anyone out.
    void admitLocked(Waiting waiting, bool fresh);
    /// Closes the oldest waiting connection of `address` (of any address when null) that has sent nothing: new and
    /// idle, or kept alive between requests. False when there is none. Caller holds mutex_.
    bool evictIdleLocked(const std::string* address);
    /// Sends `answer` (if any), then closes the connection after reading what the client still sends (kLinger).
    /// Caller holds mutex_.
    void closeAfterLocked(socket_t sock, const std::string& answer);
    void forgetLocked(const std::string& address, bool reading);
    void wake();

    class Queue final : public httplib::TaskQueue {
    public:
        explicit Queue(GuardedServer& owner) : owner_(owner) {}
        // Admission only: the gate decides when a worker serves the connection
        bool enqueue(std::function<void()> fn) override {
            fn();
            return true;
        }
        void shutdown() override { owner_.shutdownGate(); }

    private:
        GuardedServer& owner_;
    };

    const ConnectionLimits limits_;
    std::mutex mutex_;
    std::vector<Waiting> waiting_;
    uint64_t nextId_ = 0;
    std::vector<Lingering> lingering_;  // only the gate thread removes from it (it holds indexes while it polls)
    std::list<std::shared_ptr<Serving>> serving_;
    std::condition_variable served_;  // a connection left serving_
    std::map<std::string, int> arriving_;  // per address: waiting, or serving before the handler
    std::map<std::string, int> reading_;   // per address: serving before the handler
    bool stopping_ = false;
    std::thread gate_;
    std::unique_ptr<httplib::ThreadPool> pool_;
#ifndef _WIN32
    int wakeRead_ = -1;
    int wakeWrite_ = -1;
#endif

    static thread_local Serving* current_;
};

thread_local GuardedServer::Serving* GuardedServer::current_ = nullptr;

GuardedServer::GuardedServer(const ConnectionLimits& limits) : limits_(limits) {
    // httplib's own keep-alive loop would hand sockets to its workers without process_and_close_socket: the gate is it
    set_keep_alive_parking(false);
    new_task_queue = [this] {
        startGate();
        return new Queue(*this);
    };
}

GuardedServer::~GuardedServer() { shutdownGate(); }

void GuardedServer::startGate() {
    std::lock_guard lock(mutex_);
    if (gate_.joinable()) return;
#ifndef _WIN32
    int fds[2];
    if (::pipe(fds) == 0) {
        wakeRead_ = fds[0];
        wakeWrite_ = fds[1];
        net::setNonBlocking(wakeRead_);
        net::setNonBlocking(wakeWrite_);
    }
#endif
    pool_ = std::make_unique<httplib::ThreadPool>(std::min<size_t>(8, static_cast<size_t>(limits_.workers)),
                                                  static_cast<size_t>(limits_.workers));
    gate_ = std::thread([this] { gateLoop(); });
}

void GuardedServer::wake() {
#ifndef _WIN32
    if (wakeWrite_ >= 0) {
        char c = 0;
        (void)!::write(wakeWrite_, &c, 1);  // a full pipe wakes the gate already
    }
#endif
}

void GuardedServer::shutdownGate() {
    {
        std::lock_guard lock(mutex_);
        if (!gate_.joinable() && !pool_) return;
        stopping_ = true;
        for (const Waiting& w : waiting_) httplib::detail::close_socket(w.sock);
        waiting_.clear();
        for (const Lingering& l : lingering_) httplib::detail::close_socket(l.sock);
        lingering_.clear();
        // Reads that wait for a body end now; handlers end by themselves (live streams see the server stop), but
        // for a client that does not read its answer: it would hold the stop until the write times out, per answer
        for (const auto& s : serving_) {
            if (!s->handling) httplib::detail::shutdown_socket(s->connection.sock);
        }
    }
    wake();
    if (gate_.joinable()) gate_.join();
    {
        std::unique_lock lock(mutex_);
        served_.wait_for(lock, kStopGrace, [this] { return serving_.empty(); });
        for (const auto& s : serving_) httplib::detail::shutdown_socket(s->connection.sock);
    }
    if (pool_) pool_->shutdown();
    std::lock_guard lock(mutex_);
    pool_.reset();
#ifndef _WIN32
    if (wakeRead_ >= 0) ::close(wakeRead_);
    if (wakeWrite_ >= 0) ::close(wakeWrite_);
    wakeRead_ = wakeWrite_ = -1;
#endif
}

bool GuardedServer::process_and_close_socket(socket_t sock) {
    Waiting w{sock, {}, 0, {}, 0, {}, {}, 0, false, 0, 0};
    httplib::detail::get_remote_ip_and_port(sock, w.address, w.port);
    httplib::detail::get_local_ip_and_port(sock, w.localAddress, w.localPort);
    {
        std::lock_guard lock(mutex_);
        admitLocked(std::move(w), true);
    }
    wake();
    return true;
}

void GuardedServer::admitLocked(Waiting w, bool fresh) {
    if (stopping_) {
        httplib::detail::close_socket(w.sock);
        return;
    }
    // Full: an idle connection (of this address, or of anyone for the overall limit) gives up its place first
    bool address = arriving_[w.address] >= limits_.perAddress && !evictIdleLocked(&w.address);
    bool overall = !address && static_cast<int>(waiting_.size()) >= limits_.waiting && !evictIdleLocked(nullptr);
    if (address || overall) {
        if (arriving_[w.address] == 0) arriving_.erase(w.address);
        // A kept-alive connection gets no answer: its client opens a new one when it needs it
        closeAfterLocked(w.sock, !fresh ? std::string()
                                        : refusal(503, "Service Unavailable", "busy",
                                                  address ? std::format("too many connections from this address are still sending their "
                                                                        "requests ({} at a time); try again in a moment", limits_.perAddress)
                                                          : std::string("too many connections are sending their requests; try again in a moment")));
        return;
    }
    arriving_[w.address]++;
    w.id = ++nextId_;
    auto now = SteadyClock::now();
    w.deadline = now + limits_.headers;
    w.nextPeek = now;
    w.seen = 0;
    w.ready = false;
    waiting_.push_back(std::move(w));
}

bool GuardedServer::evictIdleLocked(const std::string* address) {
    int looked = 0;
    // Waiting since: its deadline is its arrival (or its last answer) plus the time for the headers
    auto idleBefore = SteadyClock::now() + limits_.headers - limits_.idleGrace;
    for (auto it = waiting_.begin(); it != waiting_.end() && looked < 32; ++it) {  // oldest first
        if (it->ready || it->seen > 0 || it->deadline > idleBefore || (address && it->address != *address)) continue;
        looked++;
        if (readableNow(it->sock)) continue;  // its request (or its end) has come meanwhile: the gate looks at it
        httplib::detail::close_socket(it->sock);
        forgetLocked(it->address, false);
        waiting_.erase(it);
        return true;
    }
    return false;
}

void GuardedServer::closeAfterLocked(socket_t sock, const std::string& answer) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    net::setNonBlocking(sock);
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    // A connection's send buffer holds far more than this short answer: the send does not wait
    if (!answer.empty()) (void)httplib::detail::send_socket(sock, answer.data(), answer.size(), flags);
#ifdef _WIN32
    ::shutdown(sock, SD_SEND);
#else
    ::shutdown(sock, SHUT_WR);
#endif
    // What the client sent is read, not left behind: a socket closed with unread bytes is reset, not ended
    if (!drainNow(sock) || stopping_ || lingering_.size() >= kMaxLingering) {
        httplib::detail::close_socket(sock);
        return;
    }
    lingering_.push_back({sock, SteadyClock::now() + kLinger});
}

void GuardedServer::forgetLocked(const std::string& address, bool reading) {
    for (auto* counts : {&arriving_, reading ? &reading_ : nullptr}) {
        if (!counts) continue;
        auto it = counts->find(address);
        if (it != counts->end() && --it->second <= 0) counts->erase(it);
    }
}

void GuardedServer::gateLoop() {
    std::vector<char> head(kPeekBytes);
    std::vector<net::PollFd> fds;
    std::vector<uint64_t> polled;  // the id of the waiting connection of fds[i + 1]; then the lingering ones, in order
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        auto now = SteadyClock::now();
        fds.clear();
        polled.clear();
#ifndef _WIN32
        fds.push_back({wakeRead_, POLLIN, 0});
#else
        fds.push_back({INVALID_SOCKET, 0, 0});
#endif
        auto next = now + std::chrono::milliseconds(250);
        for (const Waiting& w : waiting_) {
            next = std::min(next, w.deadline);
            if (w.ready) continue;
            if (w.nextPeek > now) {
                next = std::min(next, w.nextPeek);
                continue;
            }
#ifdef POLLRDHUP
            // Linux tells when the client has stopped sending, also with its bytes still unread
            fds.push_back({w.sock, POLLIN | POLLRDHUP, 0});
#else
            fds.push_back({w.sock, POLLIN, 0});
#endif
            polled.push_back(w.id);
        }
        // Only this thread removes lingering connections, so their indexes hold while it polls without the lock
        size_t lingeringPolled = lingering_.size();
        for (size_t i = 0; i < lingeringPolled; i++) {
            fds.push_back({lingering_[i].sock, POLLIN, 0});
            next = std::min(next, lingering_[i].until);
        }
        for (const auto& s : serving_) {
            if (!s->handling && !s->ended) next = std::min(next, s->deadline);
        }
        int timeout = static_cast<int>(std::clamp<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(next - now).count() + 1, 0, 250));
#ifdef _WIN32
        timeout = std::min(timeout, 10);  // no wake-up pipe there: look again soon
#endif
        lock.unlock();
#ifdef _WIN32
        int ready = 0;
        if (fds.size() > 1) ready = net::poll(fds.data() + 1, fds.size() - 1, timeout);
        else std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
#else
        int ready = net::poll(fds.data(), fds.size(), timeout);
#endif
        lock.lock();
        if (stopping_) break;
#ifndef _WIN32
        if (fds[0].revents) {
            char drain[64];
            while (::read(wakeRead_, drain, sizeof(drain)) > 0) {}
        }
#endif
        now = SteadyClock::now();
        // What the waiting connections sent. Others may have closed some meanwhile (to make room): found by id
        size_t firstLingering = 1 + polled.size();
        if (ready > 0) {
            for (size_t k = 1; k < firstLingering; k++) {
                if (!fds[k].revents) continue;
                auto found = std::find_if(waiting_.begin(), waiting_.end(), [&](const Waiting& w) { return w.id == polled[k - 1]; });
                if (found == waiting_.end()) continue;
                Waiting& w = *found;
                int flags = MSG_PEEK;
#ifdef MSG_DONTWAIT
                flags |= MSG_DONTWAIT;
#endif
                auto n = httplib::detail::read_socket(w.sock, head.data(), head.size(), flags);
                if (n < 0 && net::isWouldBlock(net::lastError())) {
                    w.nextPeek = now + kPeekInterval;
                    continue;
                }
                if (n <= 0) {
                    w.deadline = now;  // closed by the client (or broken): swept below without an answer
                    w.seen = 0;
                    continue;
                }
                w.seen = static_cast<size_t>(n);
                if (w.seen >= head.size() || headersComplete(std::string_view(head.data(), w.seen))) {
                    w.ready = true;
                } else {
                    w.nextPeek = now + kPeekInterval;
#ifdef POLLRDHUP
                    if (fds[k].revents & POLLRDHUP) w.deadline = now;  // the rest of its headers can never come
#endif
                }
            }
        }
        // Connections closed after their answer: read what comes, close them at their end or after kLinger
        std::vector<bool> ended(lingeringPolled, false);
        for (size_t i = 0; i < lingeringPolled; i++) {
            const net::PollFd& fd = fds[firstLingering + i];
            ended[i] = lingering_[i].until <= now || (fd.revents && !drainNow(lingering_[i].sock));
        }
        for (size_t i = lingeringPolled; i-- > 0;) {
            if (!ended[i]) continue;
            httplib::detail::close_socket(lingering_[i].sock);
            lingering_.erase(lingering_.begin() + static_cast<std::ptrdiff_t>(i));
        }
        // To a worker, in the order they came, while their address has room for one more body being read
        for (auto it = waiting_.begin(); it != waiting_.end();) {
            Waiting& w = *it;
            if (w.ready && reading_[w.address] < limits_.bodiesPerAddress) {
                reading_[w.address]++;
                auto serving = std::make_shared<Serving>(Serving{this, std::move(w), now + limits_.body, false, false});
                serving_.push_back(serving);
                it = waiting_.erase(it);
                if (!pool_->enqueue([this, serving] { serve(serving); })) {
                    serving_.remove(serving);
                    forgetLocked(serving->connection.address, true);
                    httplib::detail::close_socket(serving->connection.sock);
                }
                continue;
            }
            if (reading_[w.address] == 0) reading_.erase(w.address);
            if (w.deadline <= now) {
                if (w.ready) {
                    closeAfterLocked(w.sock, refusal(503, "Service Unavailable", "busy",
                                                     std::format("{} requests from this address are still sending their bodies; try "
                                                                 "again in a moment", limits_.bodiesPerAddress)));
                } else if (w.seen > 0) {
                    closeAfterLocked(w.sock, refusal(408, "Request Timeout", "request_timeout",
                                                     std::format("the request line and headers did not arrive within {} seconds",
                                                                 std::chrono::duration_cast<std::chrono::seconds>(limits_.headers).count())));
                } else {
                    closeAfterLocked(w.sock, {});  // idle, or closed by the client: nothing to answer
                }
                forgetLocked(w.address, false);
                it = waiting_.erase(it);
                continue;
            }
            ++it;
        }
        // A request whose handler has not started in time (a body sent a byte at a time): its read ends now
        for (const auto& s : serving_) {
            if (!s->handling && !s->ended && s->deadline <= now) {
                s->ended = true;
                httplib::detail::shutdown_socket(s->connection.sock);
            }
        }
    }
}

void GuardedServer::handling() {
    Serving* s = current_;
    if (!s) return;
    {
        std::lock_guard lock(s->server->mutex_);
        if (s->handling) return;
        s->handling = true;
        s->server->forgetLocked(s->connection.address, true);
    }
    s->server->wake();  // a request of the same address may wait for this one's place
}

void GuardedServer::serve(std::shared_ptr<Serving> serving) {
    Waiting& c = serving->connection;
    current_ = serving.get();
    bool keep = false;
    {
        httplib::detail::SocketStream stream(c.sock, read_timeout_sec_, read_timeout_usec_, write_timeout_sec_, write_timeout_usec_);
        for (;;) {
            c.served++;
            bool closeConnection = c.served >= keep_alive_max_count_;
            {
                std::lock_guard lock(mutex_);
                closeConnection = closeConnection || stopping_;
            }
            bool connectionClosed = false;
            bool ok = serve_guarded([&] {
                return process_request(stream, c.address, c.port, c.localAddress, c.localPort, closeConnection, connectionClosed, nullptr);
            });
            if (!ok || connectionClosed || closeConnection) break;
            if (!stream.is_readable()) {
                keep = true;
                break;
            }
            // The next request came with this one (pipelined) and is read already: served here, as a new arrival
            std::lock_guard lock(mutex_);
            if (serving->handling) {
                serving->handling = false;
                arriving_[c.address]++;
                reading_[c.address]++;
            }
            serving->deadline = SteadyClock::now() + limits_.body;
        }
    }
    current_ = nullptr;
    std::unique_lock lock(mutex_);
    serving_.remove(serving);
    served_.notify_all();
    if (!serving->handling) forgetLocked(c.address, true);
    if (keep && !serving->ended && !stopping_) {
        admitLocked(std::move(c), false);  // the next request waits in the gate, not here
        lock.unlock();
        wake();
        return;
    }
    lock.unlock();
    httplib::detail::drain_and_close_socket(c.sock);
    wake();
}

namespace {

/// Marks the request on this thread as being handled (GuardedServer::handling) for the handler's lifetime.
void enteringHandler() { GuardedServer::handling(); }

}  // namespace

WebServer::WebServer(ApiService& api, Auth& auth, McpServer& mcp, Fleet* fleet)
    : api_(api), auth_(auth), mcp_(mcp), fleet_(fleet) {
    addRoutes();
}

namespace {

/// Whether `address` (as inet_ntop writes it) is one of this device's, from a list made at most every 30 s: the
/// Origin check runs on every MCP request, and listing the interfaces is a system call or two, not a socket
bool isDeviceAddress(const std::string& address) {
    static std::mutex mutex;
    static std::vector<std::string> addresses;
    static std::chrono::steady_clock::time_point listedAt{};
    std::lock_guard lock(mutex);
    auto now = std::chrono::steady_clock::now();
    if (listedAt == std::chrono::steady_clock::time_point{} || now - listedAt > std::chrono::seconds(30)) {
        addresses = deviceAddresses();
        listedAt = now;
    }
    return std::find(addresses.begin(), addresses.end(), address) != addresses.end();
}

}  // namespace

bool WebServer::isOwnOrigin(std::string_view origin) {
    size_t scheme = origin.find("://");
    if (scheme == std::string_view::npos || (origin.substr(0, scheme) != "http" && origin.substr(0, scheme) != "https")) return false;
    std::string_view rest = origin.substr(scheme + 3);
    std::string host;
    if (rest.starts_with('[')) {
        size_t bracket = rest.find(']');
        if (bracket == std::string_view::npos) return false;
        host = rest.substr(1, bracket - 1);
        rest = rest.substr(bracket + 1);
    } else {
        size_t colon = rest.find(':');
        host = rest.substr(0, colon);
        rest = colon == std::string_view::npos ? std::string_view() : rest.substr(colon);
    }
    // Nothing but an optional port may follow (an Origin has no path)
    if (!rest.empty() && (rest.size() < 2 || rest[0] != ':' ||
                          !std::all_of(rest.begin() + 1, rest.end(), [](char c) { return c >= '0' && c <= '9'; }))) {
        return false;
    }
    for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (host.ends_with('.')) host.pop_back();
    if (host.empty()) return false;
    if (host == "localhost" || host.ends_with(".localhost")) return true;
    in_addr v4{};
    in6_addr v6{};
    char canonical[INET6_ADDRSTRLEN] = {};
    if (inet_pton(AF_INET, host.c_str(), &v4) == 1) {
        if (host.starts_with("127.")) return true;
        return inet_ntop(AF_INET, &v4, canonical, sizeof(canonical)) && isDeviceAddress(canonical);
    }
    if (inet_pton(AF_INET6, host.c_str(), &v6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&v6)) return true;
        return inet_ntop(AF_INET6, &v6, canonical, sizeof(canonical)) && isDeviceAddress(canonical);
    }
    // A name: only this device's own (never resolved, so a rebound name cannot pass as one of its addresses)
    std::string name = net::hostname();
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (name.empty()) return false;
    std::string shortName = name.substr(0, name.find('.'));
    return host == name || host == shortName || host == shortName + ".local";
}

json WebServer::plcList() const { return fleet_ ? fleet_->plcs() : api_.listPlcs(); }

void WebServer::proxyToDevice(const Request& req, Response& res, const std::string& route, const Principal& who) {
    std::string id = req.path_params.at("id");
    auto url = fleet_->deviceFor(id);
    if (!url) throw ApiError(url.error().status, url.error().code, url.error().message);
    // A rename through the fleet must not give two devices the same id: the fleet could not tell them apart
    if ((route == "/api/v1/plcs/:id" && req.method == "PATCH") || route == "/api/v1/plcs/:id/setup") {
        json changes = parseJson(req.body);
        if (changes.is_object() && changes.contains("id") && changes["id"].is_string() && changes["id"] != id) {
            std::string next = changes["id"].get<std::string>();
            if (auto other = fleet_->otherDeviceWith(next, *url)) {
                throw ApiError(409, "conflict", std::format("PLC id '{}' is already used by {} in this fleet", next, *other));
            }
        }
    }
    std::string target = req.target;
    // The event list (not the stream): the device tells them apart by ?limit or Accept, and only the query reaches it
    if (route == "/api/v1/plcs/:id/events" && !req.has_param("limit")) target += (target.find('?') == std::string::npos ? "?" : "&") + std::string("limit=50");
    std::map<std::string, std::string> headers;
    if (req.has_header("If-Match")) headers["If-Match"] = req.get_header_value("If-Match");
    headers[kOnBehalfHeader] = who.onBehalfOf.empty() ? who.name : std::format("{} via {}", who.onBehalfOf, who.name);
    auto reply = fleet_->send(*url, req.method, target, req.body, req.get_header_value("Content-Type"), headers);
    if (!reply) throw ApiError(reply.error().status, reply.error().code, std::format("PLC '{}': {}", id, reply.error().message));
    // The device refusing the fleet's token is the fleet's problem, not the user's session (the panel would sign out)
    if (reply->status == 401 || reply->status == 403 || reply->status == 429) {
        throw ApiError(502, "device_refused", std::format("the device of PLC '{}' ({}) does not accept the fleet's token "
                                                          "(set SIMPLEPLC_DEVICE_TOKEN to its admin SIMPLEPLC_TOKEN)", id, *url));
    }
    // Only what devices send: JSON, or text for program sources. Anything else (HTML from a device that is
    // not what it seems) must not reach the browser on the fleet's origin.
    const std::string& type = reply->contentType;
    if (!type.starts_with("application/json") && !type.starts_with("text/plain")) {
        throw ApiError(502, "device_bad_answer", std::format("the device of PLC '{}' answered '{}', not JSON or text", id, type));
    }
    if (req.method != "GET" && reply->status < 300) fleet_->refresh(*url);  // e.g. a rename: the fleet knows at once
    if (!reply->etag.empty()) res.set_header("ETag", reply->etag);
    res.status = reply->status;
    res.set_content(reply->body, type);
}

void WebServer::streamFromDevice(const Request& req, Response& res) {
    std::string id = req.path_params.at("id");
    auto url = fleet_->deviceFor(id);
    if (!url) throw ApiError(url.error().status, url.error().code, url.error().message);
    // An offline device gets an error the panel can see, not an empty stream it reconnects to forever
    if (auto ready = fleet_->available(*url); !ready) {
        throw ApiError(ready.error().status, ready.error().code, std::format("PLC '{}': {}", id, ready.error().message));
    }
    takeStreamSlot();
    auto authorized = stillAuthorized(req);
    std::string target = req.target;
    std::string device = *url;
    res.set_header("Cache-Control", "no-cache");
    res.set_header("X-Accel-Buffering", "no");
    res.set_chunked_content_provider(
        "text/event-stream",
        [this, device, target, id, authorized](size_t, httplib::DataSink& sink) {
            auto lastAuth = std::chrono::steady_clock::now();
            auto streamed = fleet_->stream(device, target, [&](std::string_view chunk) {
                if (stopping_) return false;
                if (std::chrono::steady_clock::now() - lastAuth > kReauthorize) {
                    if (!authorized()) return false;
                    lastAuth = std::chrono::steady_clock::now();
                }
                return sink.write(chunk.data(), chunk.size());
            });
            // The device no longer has this PLC (renamed, set up anew): say so, as a device's own stream does.
            // A device that went offline or fell silent: say so too, so the panel stops showing its values as live.
            if (!streamed && streamed.error().status == 404) {
                std::string gone = sseEvent("gone", {{"id", id}});
                sink.write(gone.data(), gone.size());
            } else if (!streamed) {
                std::string offline = sseEvent("offline", {{"id", id}, {"code", streamed.error().code},
                                                           {"message", std::format("PLC '{}': {}", id, streamed.error().message)}});
                sink.write(offline.data(), offline.size());
            }
            sink.done();
            return true;
        },
        [this](bool) { streams_--; });
}

WebServer::~WebServer() { stop(); }

std::expected<int, std::string> WebServer::start(const std::string& listen, int port, bool tryNext) {
    int last = tryNext && port > 0 ? std::min(port + 10, 65535) : port;
    for (int p = port; p <= last; p++) {
        // httplib marks a server whose bind failed as finished: each port gets a new one
        newServer();
        int bound = p;
        if (p == 0) bound = server_->bind_to_any_port(listen);
        else if (!server_->bind_to_port(listen, p)) bound = -1;
        if (bound > 0) {
            thread_ = std::thread([this] { server_->listen_after_bind(); });
            server_->wait_until_ready();
            api_.setWebEndpoint(listen, bound);
            return bound;
        }
    }
    // Say why: an address the device does not have is fixed differently from a busy port ("" is every interface to httplib)
    if (!listen.empty() && !isOwnAddress(listen)) {
        std::string mine;
        for (const std::string& a : deviceAddresses()) mine += (mine.empty() ? "" : ", ") + a;
        return std::unexpected(std::format("cannot listen on {}: this device has no such address{}", listen,
                                           mine.empty() ? std::string() : std::format(" (its addresses: {})", mine)));
    }
    return std::unexpected(last != port ? std::format("cannot listen on {} ports {}-{}", listen, port, last)
                                        : std::format("cannot listen on {}:{}", listen, port));
}

void WebServer::newServer() {
    server_ = std::make_unique<GuardedServer>(limits_);
    registerRoutes();
}

void WebServer::stop() {
    stopping_ = true;
    if (server_) server_->stop();
    if (thread_.joinable()) thread_.join();
}

std::optional<Principal> WebServer::authenticate(const Request& req, bool& viaCookie) {
    viaCookie = false;
    if (auto bearer = bearerToken(req)) {
        auto who = auth_.token(*bearer);
        // Wrong tokens are limited per address. A correct token nobody could have guessed still works from
        // a waiting address: one misconfigured client must not lock out the others behind it (NAT, a fleet)
        if (auto wait = auth_.blockedFor(Attempt::Token, req.remote_addr); wait && !(who && auth_.unguessable(*bearer))) {
            throw tooManyAttempts(std::format("too many wrong tokens from this address; try again in {} seconds", wait), wait);
        }
        if (!who) auth_.recordFailure(Attempt::Token, req.remote_addr);
        // A fleet says who asked it. Only an admin token may say so (it could do the change itself), and the
        // events keep the token's name too: "tommy via fleet:line2"
        if (who && who->role == Role::Admin && req.has_header(kOnBehalfHeader)) who->onBehalfOf = onBehalfName(req.get_header_value(kOnBehalfHeader));
        return who;
    }
    std::string session = cookieValue(req, kSessionCookie);
    if (!session.empty()) {
        viaCookie = true;
        return auth_.session(session);
    }
    return std::nullopt;
}

std::function<bool()> WebServer::stillAuthorized(const Request& req) {
    std::optional<std::string> bearer = bearerToken(req);
    std::string session = cookieValue(req, kSessionCookie);
    return [this, bearer, session] {
        if (bearer) return auth_.token(*bearer).has_value();
        return auth_.session(session).has_value();
    };
}

void WebServer::registerRoutes() {
    // httplib's default sets SO_REUSEPORT, which let a second process bind the same port and
    // take over the requests instead of falling back to the next port
    server_->set_socket_options([](socket_t sock) {
#ifdef _WIN32
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    });
    // Above the 1 MB program limit, so an oversized program gets the store's clear refusal, not a bare 413
    server_->set_payload_max_length(2 * 1024 * 1024);
    server_->set_read_timeout(std::chrono::seconds(30));
    server_->set_write_timeout(std::chrono::seconds(10));
    // What a kept-alive connection is told: less than the gate's deadline, so its next request comes in time
    server_->set_keep_alive_timeout(std::max<std::chrono::milliseconds>(limits_.headers / 2, std::chrono::seconds(1)));

    server_->set_post_routing_handler([](const Request& req, Response& res) {
        res.set_header("X-Content-Type-Options", "nosniff");
        res.set_header("X-Frame-Options", "DENY");
        res.set_header("Referrer-Policy", "no-referrer");
        // API answers are data: opened directly in a browser, nothing in them may run
        if (req.path.starts_with("/api/") || req.path == "/mcp") {
            res.set_header("Content-Security-Policy", "default-src 'none'; frame-ancestors 'none'; sandbox");
        }
    });

    for (const Route& route : routes_) {
        auto handler = [this, &route](const Request& req, Response& res) {
            enteringHandler();
            try {
                Principal principal{"anonymous", Role::Viewer, false, {}, {}};
                if (route.access != Access::Public) {
                    bool viaCookie = false;
                    auto who = authenticate(req, viaCookie);
                    if (!who) {
                        res.set_header("WWW-Authenticate", "Bearer");
                        throw ApiError(401, "unauthorized", "sign in, or send an API token as 'Authorization: Bearer <token>'");
                    }
                    // Cookies are sent by browsers on cross-site requests; require a header they cannot add
                    if (viaCookie && req.method != "GET" && req.get_header_value("X-Requested-With") != "SimplePLC") {
                        throw ApiError(403, "forbidden", "missing header X-Requested-With: SimplePLC");
                    }
                    if (route.access == Access::Admin && who->role != Role::Admin) {
                        throw ApiError(403, "forbidden", "this needs an administrator account or admin token");
                    }
                    principal = *who;
                }
                route.handler(req, res, principal);
            } catch (const ApiError& e) {
                sendError(res, e);
            } catch (const json::exception& e) {
                // A value of the wrong type in the request; say what, without the library's numbering
                std::string what = e.what();
                if (what.starts_with("[json.exception.")) what.erase(0, what.find("] ") + 2);
                sendError(res, ApiError(400, "bad_request", "a value in the request has the wrong type: " + what));
            } catch (const std::exception& e) {
                log::write(log::Level::Error, "web", "", std::format("{} {}: {}", req.method, req.path, e.what()));
                sendError(res, ApiError(500, "internal", e.what()));
            }
        };
        if (route.method == "GET") server_->Get(route.path, handler);
        else if (route.method == "POST") server_->Post(route.path, handler);
        else if (route.method == "PUT") server_->Put(route.path, handler);
        else if (route.method == "PATCH") server_->Patch(route.path, handler);
        else if (route.method == "DELETE") server_->Delete(route.path, handler);
    }

    server_->Post("/mcp", [this](const Request& req, Response& res) {
        enteringHandler();
        handleMcp(req, res);
    });
    auto mcpOnlyPost = [](const Request&, Response& res) {
        enteringHandler();
        res.status = 405;
        res.set_header("Allow", "POST");
    };
    server_->Get("/mcp", mcpOnlyPost);
    server_->Delete("/mcp", mcpOnlyPost);

    server_->Get("/", [this](const Request& req, Response& res) {
        enteringHandler();
        serveFile(req, res, "index.html");
    });
    server_->Get(R"(/assets/(.+))", [this](const Request& req, Response& res) {
        enteringHandler();
        serveFile(req, res, req.matches[1].str());
    });
    server_->Get("/favicon.ico", [this](const Request& req, Response& res) {
        enteringHandler();
        serveFile(req, res, "icon.svg");
    });

    server_->set_error_handler([](const Request& req, Response& res) {
        if (res.status == 404 && res.body.empty() && req.path.starts_with("/api/")) {
            sendError(res, ApiError(404, "not_found", std::format("no API route {} {}", req.method, req.path)));
        }
        // httplib refuses a body over the limit before any route runs: say so as JSON (MCP: as JSON-RPC)
        if (res.status == 413 && res.body.empty()) {
            std::string message = "the request body is larger than 2 MB; a program may have up to 1 MB";
            if (req.path == "/mcp") {
                sendJson(res, 413, {{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32600}, {"message", message}}}});
            } else {
                sendError(res, ApiError(413, "too_large", message));
            }
        }
    });
}

void WebServer::serveFile(const Request& req, Response& res, std::string path) {
    const embedded::File* file = embedded::find("web/" + path);
    if (!file || path.find("..") != std::string::npos) {
        res.status = 404;
        return;
    }
    std::string etag = std::format("\"{}\"", kVersion);
    if (req.get_header_value("If-None-Match") == etag) {
        res.status = 304;
        return;
    }
    res.set_header("ETag", etag);
    res.set_header("Cache-Control", "no-cache");
    if (path == "index.html") {
        res.set_header("Content-Security-Policy",
                       "default-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data:; "
                       "connect-src 'self'; frame-ancestors 'none'; base-uri 'none'; form-action 'self'");
    }
    res.set_content(reinterpret_cast<const char*>(file->data), file->size, contentType(path));
}

void WebServer::handleMcp(const Request& req, Response& res) {
    auto rpcError = [&](int status, int code, const std::string& message) {
        sendJson(res, status, {{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", code}, {"message", message}}}});
    };
    try {
        // DNS-rebinding protection (MCP spec): a browser page may call /mcp only from this device itself. Host
        // proves nothing: a page whose name is rebound to this device sends its own name as Host and as Origin
        if (req.has_header("Origin")) {
            std::string origin = req.get_header_value("Origin");
            if (!isOwnOrigin(origin)) {
                throw ApiError(403, "forbidden", std::format("Origin '{}' is not this device: /mcp takes browser requests only from "
                                                             "pages of this device (localhost, its addresses or its host name); "
                                                             "an agent sends no Origin", onBehalfName(origin)));
            }
        }
        bool viaCookie = false;
        auto who = authenticate(req, viaCookie);
        if (!who || viaCookie) {
            res.set_header("WWW-Authenticate", "Bearer");
            throw ApiError(401, "unauthorized", "send an API token as 'Authorization: Bearer <token>' (create one under Users and tokens)");
        }
        // Streamable HTTP: a version the client says it speaks but the server does not is a 400 (MCP 2025-06-18)
        std::string version = req.get_header_value("MCP-Protocol-Version");
        if (req.has_header("MCP-Protocol-Version")) {
            if (!McpServer::supportsProtocol(version)) {
                rpcError(400, -32600, std::format("unsupported MCP-Protocol-Version '{}'; this server speaks {}", version,
                                                  McpServer::supportedProtocols()));
                return;
            }
        }
        json message = parseJson(req.body);
        if (message.is_discarded()) {
            rpcError(400, -32700, "Parse error: the body is not valid JSON (or nested deeper than " + std::to_string(kMaxJsonDepth) + ")");
            return;
        }
        if (message.is_array()) {
            // A JSON-RPC batch (protocol versions before 2025-06-18), within the limits of one request's cost
            McpServer::BatchAnswer answer = mcp_.handleBatch(message, *who, version);
            if (!answer.body) {
                res.status = 202;
                return;
            }
            res.status = answer.refused ? 400 : 200;
            res.set_content(*answer.body, "application/json");
            return;
        }
        auto response = mcp_.handle(message, *who);
        if (!response) {
            res.status = 202;
            return;
        }
        sendJson(res, 200, *response);
    } catch (const ApiError& e) {
        sendError(res, e);
    } catch (const std::exception& e) {
        // handle() answers every message itself; this is a last resort, never a bare 500
        log::write(log::Level::Error, "mcp", "", std::format("POST /mcp: {}", e.what()));
        rpcError(500, -32603, "Internal error");
    }
}

void WebServer::takeStreamSlot() {
    // One step: two requests that both saw a free place must not both take it
    if (streams_.fetch_add(1) >= kMaxStreams) {
        streams_.fetch_sub(1);
        ApiError busy(503, "busy", std::format("too many live connections (at most {}); close other panel tabs", kMaxStreams));
        busy.retryAfterS = 5;
        throw busy;
    }
}

void WebServer::streamPlc(const std::string& id, Response& res, std::function<bool()> authorized) {
    api_.getPlc(id);  // 404 before the stream starts

    struct State {
        bool first = true;
        ApiService::LiveState live;  // what the client has: a poll builds JSON for the changes only
        std::chrono::steady_clock::time_point lastStatus{};
        std::chrono::steady_clock::time_point lastPing = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point lastAuth = std::chrono::steady_clock::now();
    };
    auto state = std::make_shared<State>();
    takeStreamSlot();  // given back by the provider's releaser below
    res.set_header("Cache-Control", "no-cache");
    res.set_header("X-Accel-Buffering", "no");
    res.set_chunked_content_provider(
        "text/event-stream",
        [this, id, state, authorized](size_t, httplib::DataSink& sink) {
            if (stopping_) return false;
            std::string out;
            try {
                auto now = std::chrono::steady_clock::now();
                if (now - state->lastAuth > kReauthorize) {
                    if (!authorized()) return false;
                    state->lastAuth = now;
                }
                // Every 100 ms with 2000 tags, this must cost next to nothing while the PLC is quiet: the
                // image's versions decide whether anything is read at all
                if (auto values = api_.liveValues(id, state->live)) out += sseEvent("values", *values);
                if (state->first || now - state->lastStatus > std::chrono::seconds(1)) {
                    json summary = api_.getPlc(id);
                    out += sseEvent("status", summary);
                    state->lastStatus = now;
                }
                if (out.empty() && now - state->lastPing > std::chrono::seconds(15)) {
                    out = ": ping\n\n";
                }
                if (!out.empty()) state->lastPing = now;
                state->first = false;
            } catch (const ApiError&) {
                out = sseEvent("gone", {{"id", id}});
                sink.write(out.data(), out.size());
                return false;
            } catch (const std::exception&) {
                return false;
            }
            if (!out.empty() && !sink.write(out.data(), out.size())) return false;
            nap(stopping_, 100);
            return !stopping_;
        },
        [this](bool) { streams_--; });
}

void WebServer::streamEvents(Response& res, uint64_t sinceSeq, std::function<bool()> authorized) {
    struct State {
        uint64_t logSeq = 0;
        std::chrono::steady_clock::time_point lastPlcs{};
        std::chrono::steady_clock::time_point lastPing = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point lastAuth = std::chrono::steady_clock::now();
    };
    auto state = std::make_shared<State>();
    state->logSeq = sinceSeq;
    takeStreamSlot();  // given back by the provider's releaser below
    res.set_header("Cache-Control", "no-cache");
    res.set_header("X-Accel-Buffering", "no");
    res.set_chunked_content_provider(
        "text/event-stream",
        [this, state, authorized](size_t, httplib::DataSink& sink) {
            if (stopping_) return false;
            std::string out;
            try {
                auto now = std::chrono::steady_clock::now();
                if (now - state->lastAuth > kReauthorize) {
                    if (!authorized()) return false;
                    state->lastAuth = now;
                }
                json logs = api_.logs(state->logSeq, "", "", 500);
                if (!logs["records"].empty()) out += sseEvent("logs", logs["records"]);
                state->logSeq = logs["last_seq"].get<uint64_t>();
                if (now - state->lastPlcs > std::chrono::seconds(2)) {
                    out += sseEvent("plcs", plcList());
                    state->lastPlcs = now;
                }
                if (out.empty() && now - state->lastPing > std::chrono::seconds(15)) out = ": ping\n\n";
                if (!out.empty()) state->lastPing = now;
            } catch (const std::exception&) {
                return false;
            }
            if (!out.empty() && !sink.write(out.data(), out.size())) return false;
            log::waitForNewer(state->logSeq, std::chrono::milliseconds(250));
            return !stopping_;
        },
        [this](bool) { streams_--; });
}

json WebServer::openApi() const {
    json paths = json::object();
    std::regex param(R"(:([A-Za-z_]+))");
    for (const Route& route : routes_) {
        std::string path = std::regex_replace(route.path, param, "{$1}");
        json op = {{"summary", route.summary}, {"responses", {{"200", {{"description", "OK"}}}}}};
        json parameters = json::array();
        for (std::sregex_iterator it(route.path.begin(), route.path.end(), param), end; it != end; ++it) {
            parameters.push_back({{"name", (*it)[1].str()}, {"in", "path"}, {"required", true}, {"schema", {{"type", "string"}}}});
        }
        if (!parameters.empty()) op["parameters"] = parameters;
        if (route.access == Access::Public) op["security"] = json::array();
        if (route.access == Access::Admin) op["description"] = "Requires an administrator.";
        std::string method = route.method;
        std::transform(method.begin(), method.end(), method.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        paths[path][method] = op;
    }
    paths["/mcp"]["post"] = {{"summary", "Model Context Protocol endpoint (Streamable HTTP, JSON responses)"},
                             {"responses", {{"200", {{"description", "JSON-RPC response"}}}, {"202", {{"description", "Notification accepted"}}}}}};
    return {{"openapi", "3.1.0"},
            {"info", {{"title", "SimplePLC API"}, {"version", kVersion},
                      {"description", "Manage soft PLCs: programs, tags, values, users and tokens."}}},
            {"components", {{"securitySchemes", {{"bearer", {{"type", "http"}, {"scheme", "bearer"}}},
                                                 {"session", {{"type", "apiKey"}, {"in", "cookie"}, {"name", kSessionCookie}}}}}}},
            {"security", json::array({{{"bearer", json::array()}}, {{"session", json::array()}}})},
            {"paths", paths}};
}

void WebServer::addRoutes() {
    auto add = [this](std::string method, std::string path, std::string summary, Access access, Handler handler) {
        routes_.push_back({std::move(method), std::move(path), std::move(summary), access, std::move(handler)});
    };
    auto id = [](const Request& req) { return req.path_params.at("id"); };
    const Access Public = Access::Public, Viewer = Access::Viewer, Admin = Access::Admin;

    // ── Authentication ──
    add("GET", "/api/v1/auth/state", "Whether setup is needed and who is signed in", Public,
        [this](const Request& req, Response& res, const Principal&) {
            bool viaCookie = false;
            auto who = authenticate(req, viaCookie);
            sendJson(res, 200, {{"needs_setup", auth_.needsSetup()},
                                {"version", kVersion},
                                {"mode", fleet_ ? "fleet" : "device"},
                                {"user", who ? json{{"name", who->name}, {"role", roleName(who->role)}} : json(nullptr)}});
        });
    add("POST", "/api/v1/auth/setup", "Create the first administrator (needs the setup code from the console)", Public,
        [this](const Request& req, Response& res, const Principal&) {
            json b = body(req);
            auto session = auth_.setup(b.value("setup_code", ""), b.value("username", ""), b.value("password", ""),
                                       req.remote_addr);
            if (!session) {
                const AuthError& e = session.error();
                if (e.kind == AuthError::Blocked) throw tooManyAttempts(e, e.retryAfterS);
                throw ApiError(422, e.kind == AuthError::Wrong ? "wrong_setup_code" : "invalid", e);
            }
            setSessionCookie(res, *session);
            sendJson(res, 200, {{"user", {{"name", b.value("username", "")}, {"role", "admin"}}}});
        });
    add("POST", "/api/v1/auth/setup/check", "Check the setup code ({\"code\"}) without using it, before asking for the account", Public,
        [this](const Request& req, Response& res, const Principal&) {
            json b = body(req);
            if (!b.is_object() || !b.contains("code") || !b["code"].is_string()) {
                throw ApiError(400, "bad_request", "send {\"code\": \"<the setup code from the console>\"}");
            }
            // Compared exactly as /auth/setup compares it, so a code that passes here passes there
            Auth::SetupCodeCheck check = auth_.checkSetupCode(b["code"].get<std::string>(), req.remote_addr);
            switch (check.result) {
                case Auth::SetupCodeCheck::Ok: sendJson(res, 200, {{"ok", true}}); return;
                case Auth::SetupCodeCheck::Done: throw ApiError(409, "setup_done", check.message);
                case Auth::SetupCodeCheck::Blocked:
                    throw tooManyAttempts(check.message, auth_.blockedFor(Attempt::Password, req.remote_addr));
                case Auth::SetupCodeCheck::Wrong: throw ApiError(403, "wrong_setup_code", check.message);
            }
        });
    add("POST", "/api/v1/auth/login", "Sign in; sets a session cookie", Public,
        [this](const Request& req, Response& res, const Principal&) {
            json b = body(req);
            std::string user = b.value("username", "");
            auto session = auth_.login(user, b.value("password", ""), req.remote_addr);
            if (!session) {
                // Waiting is not a wrong password: 429 with how long, so a client waits instead of asking again
                const AuthError& e = session.error();
                if (e.kind == AuthError::Blocked || e.kind == AuthError::Busy) throw tooManyAttempts(e, e.retryAfterS);
                throw ApiError(401, "unauthorized", e);
            }
            setSessionCookie(res, *session);
            auto principal = auth_.session(*session);
            sendJson(res, 200, {{"user", {{"name", user}, {"role", roleName(principal ? principal->role : Role::Viewer)}}}});
        });
    add("POST", "/api/v1/auth/logout", "Sign out", Public, [this](const Request& req, Response& res, const Principal&) {
        auth_.logout(cookieValue(req, kSessionCookie));
        setSessionCookie(res, "", true);
        sendJson(res, 200, {{"ok", true}});
    });

    // ── System ──
    add("GET", "/api/v1/status", "Version, uptime and warnings (a fleet: its devices)", Viewer,
        [this](const Request&, Response& res, const Principal&) { sendJson(res, 200, fleet_ ? fleet_->status() : api_.status()); });
    add("GET", "/api/v1/logs", "Log records (?since=&level=&plc=&limit=)", Viewer,
        [this](const Request& req, Response& res, const Principal&) {
            sendJson(res, 200, api_.logs(seqParam(req, "since"), param(req, "level"), param(req, "plc"),
                                         static_cast<size_t>(intParam(req, "limit", 500, 1, 2000))));
        });
    add("GET", "/api/v1/events", "Live log records and PLC summaries (Server-Sent Events)", Viewer,
        [this](const Request& req, Response& res, const Principal&) {
            streamEvents(res, seqParam(req, "since"), stillAuthorized(req));
        });
    add("GET", "/api/v1/settings", "Web and log settings", Admin,
        [this](const Request&, Response& res, const Principal&) { sendJson(res, 200, api_.settings()); });
    add("PATCH", "/api/v1/settings", "Change web and log settings", Admin,
        [this](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.updateSettings(body(req), &who)); });
    add("GET", "/api/v1/examples", "Bundled example programs", Viewer,
        [this](const Request&, Response& res, const Principal&) { sendJson(res, 200, api_.examples()); });
    add("GET", "/api/v1/examples/:name", "One example with its programs", Viewer,
        [this](const Request& req, Response& res, const Principal&) { sendJson(res, 200, api_.example(req.path_params.at("name"))); });
    add("GET", "/api/v1/docs/structured-text", "Structured Text reference (Markdown)", Viewer,
        [this](const Request&, Response& res, const Principal&) {
            res.set_content(api_.languageReference(), "text/markdown; charset=utf-8");
        });
    add("GET", "/api/v1/docs/st-compliance", "IEC 61131-3 compliance statement (Markdown)", Viewer,
        [this](const Request&, Response& res, const Principal&) {
            res.set_content(api_.complianceStatement(), "text/markdown; charset=utf-8");
        });
    add("GET", "/api/v1/openapi.json", "This API description", Public,
        [this](const Request&, Response& res, const Principal&) { sendJson(res, 200, openApi()); });

    // ── The PLC (a device has one; a fleet lists its devices' PLCs) ──
    add("GET", "/api/v1/plcs", "The PLC with state and statistics (a fleet: all its devices' PLCs)", Viewer,
        [this](const Request&, Response& res, const Principal&) { sendJson(res, 200, plcList()); });
    add("GET", "/api/v1/plcs/:id", "The PLC with configuration and statistics", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) { sendJson(res, 200, withVersion(res, api_.getPlc(id(req)))); });
    add("PATCH", "/api/v1/plcs/:id", "Change the PLC (JSON merge patch of its configuration)", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, withVersion(res, api_.updatePlc(id(req), body(req), changeOptions(req), &who))); });
    add("POST", "/api/v1/plcs/:id/setup", "Set the PLC up from scratch: name, tags, tasks, program (or an example)", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, withVersion(res, api_.setupPlc(id(req), body(req), changeOptions(req), &who))); });
    add("GET", "/api/v1/plcs/:id/device", "The device the PLC runs on: model, OS, CPU, memory, storage, network", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) { sendJson(res, 200, api_.device(id(req))); });
    add("POST", "/api/v1/plcs/:id/run", "Start the programs (RUN)", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.runPlc(id(req), &who)); });
    add("POST", "/api/v1/plcs/:id/stop", "Stop the programs (STOP)", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.stopPlc(id(req), &who)); });
    add("POST", "/api/v1/plcs/:id/restart", "Cold restart: reset values, reload programs, RUN", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.restartPlc(id(req), &who)); });
    add("GET", "/api/v1/plcs/:id/events", "Live values and status (Server-Sent Events)", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) { streamPlc(id(req), res, stillAuthorized(req)); });

    // ── Tags and values ──
    add("GET", "/api/v1/plcs/:id/tags", "Tags with current values", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) { sendJson(res, 200, api_.tags(id(req))); });
    add("PUT", "/api/v1/plcs/:id/tags", "Replace the tag table", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.setTags(id(req), body(req), changeOptions(req), &who)); });
    add("POST", "/api/v1/plcs/:id/tags", "Add a tag", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 201, api_.addTag(id(req), body(req), changeOptions(req), &who)); });
    add("PATCH", "/api/v1/plcs/:id/tags/:name", "Change a tag", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) {
            sendJson(res, 200, api_.updateTag(id(req), req.path_params.at("name"), body(req), changeOptions(req), &who));
        });
    add("DELETE", "/api/v1/plcs/:id/tags/:name", "Delete a tag", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) {
            api_.deleteTag(id(req), req.path_params.at("name"), changeOptions(req), &who);
            sendJson(res, 200, {{"deleted", req.path_params.at("name")}});
        });
    add("GET", "/api/v1/plcs/:id/values", "Tag values (?tags=a,b; all when omitted)", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) {
            std::vector<std::string> names;
            std::string list = param(req, "tags");
            for (size_t pos = 0; pos < list.size();) {
                size_t comma = list.find(',', pos);
                if (comma == std::string::npos) comma = list.size();
                if (comma > pos) names.push_back(list.substr(pos, comma - pos));
                pos = comma + 1;
            }
            sendJson(res, 200, api_.values(id(req), names));
        });
    add("PUT", "/api/v1/plcs/:id/values", "Write tag values atomically ({\"tag\": value})", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.writeValues(id(req), body(req), &who)); });
    add("GET", "/api/v1/plcs/:id/areas/:area", "Raw entries (?start=&count=)", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) {
            sendJson(res, 200, api_.readArea(id(req), req.path_params.at("area"), intParam(req, "start", 0), intParam(req, "count", 1)));
        });
    add("PUT", "/api/v1/plcs/:id/areas/:area", "Write raw entries ({\"start\", \"values\"})", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) {
            sendJson(res, 200, api_.writeArea(id(req), req.path_params.at("area"), body(req), &who));
        });
    add("GET", "/api/v1/plcs/:id/forces", "Forced entries", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) { sendJson(res, 200, api_.forces(id(req))); });
    add("POST", "/api/v1/plcs/:id/forces", "Force tags ({\"tag\": value})", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.force(id(req), body(req), &who)); });
    add("DELETE", "/api/v1/plcs/:id/forces", "Release forces ({\"tags\": [...]} or all)", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.release(id(req), body(req), &who)); });

    // ── Tasks and programs ──
    add("GET", "/api/v1/plcs/:id/tasks", "Tasks with cycle statistics and errors", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) { sendJson(res, 200, api_.tasks(id(req))); });
    add("PATCH", "/api/v1/plcs/:id/tasks/:task", "Change a task (cycle_ms, program, enabled)", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) {
            sendJson(res, 200, api_.updateTask(id(req), req.path_params.at("task"), body(req), changeOptions(req), &who));
        });
    add("GET", "/api/v1/plcs/:id/variables", "Program variables of a task (?task=&prefix=)", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) {
            sendJson(res, 200, api_.variables(id(req), param(req, "task"), param(req, "prefix")));
        });
    add("PUT", "/api/v1/plcs/:id/variables", "Write program variables ({\"task\", \"values\": {\"MAIN.X\": 1}})", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.setVariables(id(req), body(req), &who)); });
    add("GET", "/api/v1/plcs/:id/programs", "Programs", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) { sendJson(res, 200, api_.programs(id(req))); });
    add("GET", "/api/v1/plcs/:id/programs/:name", "Program source (text; ETag: its version for If-Match)", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) {
            std::string source = api_.programSource(id(req), req.path_params.at("name"));
            res.set_header("ETag", "\"" + sourceHash(source) + "\"");
            res.set_content(source, "text/plain; charset=utf-8");
        });
    add("PUT", "/api/v1/plcs/:id/programs/:name",
        "Save a program and load it (?deploy=false to only save; If-Match: the ETag read, 412 if it changed)", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) {
            sendJson(res, 200, api_.saveProgram(id(req), req.path_params.at("name"), sourceFrom(req), boolParam(req, "deploy", true),
                                                ifMatch(req), &who));
        });
    add("GET", "/api/v1/plcs/:id/programs/:name/deployed", "The files the tasks run the program with (what a restart runs)", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) {
            sendJson(res, 200, api_.deployedProgram(id(req), req.path_params.at("name")));
        });
    add("POST", "/api/v1/plcs/:id/programs/:name/check", "Compile source as this program without saving it (text/plain or {\"source\"})", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) {
            // {"source", "tags"}: check against other tags than the PLC's (e.g. before setting them up)
            json tags = nullptr;
            if (mediaType(req) == "application/json") {
                json b = body(req);
                if (b.is_object() && b.contains("tags")) tags = b["tags"];
            }
            sendJson(res, 200, api_.checkProgram(id(req), req.path_params.at("name"), sourceFrom(req), tags));
        });
    add("GET", "/api/v1/plcs/:id/programs/:name/compiled", "The program as compiled: diagnostics, memory and listing", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) {
            sendJson(res, 200, api_.compiledProgram(id(req), req.path_params.at("name")));
        });
    add("DELETE", "/api/v1/plcs/:id/programs/:name", "Delete a program no task runs and no program uses (its history keeps it)", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) {
            api_.deleteProgram(id(req), req.path_params.at("name"), &who);
            sendJson(res, 200, {{"deleted", req.path_params.at("name")}});
        });
    add("GET", "/api/v1/plcs/:id/programs/:name/history", "Earlier versions of a program", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) {
            sendJson(res, 200, api_.programHistory(id(req), req.path_params.at("name")));
        });
    add("GET", "/api/v1/plcs/:id/programs/:name/history/:version", "Source of an earlier version", Viewer,
        [this, id](const Request& req, Response& res, const Principal&) {
            res.set_content(api_.programVersion(id(req), req.path_params.at("name"), req.path_params.at("version")),
                            "text/plain; charset=utf-8");
        });
    add("POST", "/api/v1/plcs/:id/programs/:name/restore", "Restore an earlier version ({\"version\"})", Admin,
        [this, id](const Request& req, Response& res, const Principal& who) {
            json b = body(req);
            sendJson(res, 200, api_.restoreProgram(id(req), req.path_params.at("name"), b.value("version", ""), b.value("deploy", true), &who));
        });

    // ── Users and tokens ──
    add("GET", "/api/v1/users", "Users", Admin,
        [this](const Request&, Response& res, const Principal&) { sendJson(res, 200, api_.users()); });
    add("POST", "/api/v1/users", "Add a user ({name, password, role})", Admin,
        [this](const Request& req, Response& res, const Principal& who) { sendJson(res, 201, api_.addUser(body(req), &who)); });
    add("DELETE", "/api/v1/users/:name", "Remove a user", Admin,
        [this](const Request& req, Response& res, const Principal& who) {
            sendJson(res, 200, api_.removeUser(req.path_params.at("name"), who));
        });
    add("PUT", "/api/v1/users/:name/password", "Change a password (your own, or any as administrator)", Viewer,
        [this](const Request& req, Response& res, const Principal& who) {
            sendJson(res, 200, api_.setPassword(req.path_params.at("name"), body(req), who));
        });
    add("GET", "/api/v1/tokens", "API tokens", Admin,
        [this](const Request&, Response& res, const Principal&) { sendJson(res, 200, api_.tokens()); });
    add("POST", "/api/v1/tokens", "Create an API token ({name, role}); the token is shown once", Admin,
        [this](const Request& req, Response& res, const Principal& who) { sendJson(res, 201, api_.createToken(body(req), who)); });
    add("DELETE", "/api/v1/tokens/:token", "Revoke an API token", Admin,
        [this](const Request& req, Response& res, const Principal& who) {
            api_.revokeToken(req.path_params.at("token"), &who);
            sendJson(res, 200, {{"revoked", req.path_params.at("token")}});
        });

    // ── Events and probing ──
    // The PLC's events share the route of its live stream: ?limit= or Accept: application/json asks for the list
    for (Route& route : routes_) {
        if (route.path != "/api/v1/plcs/:id/events") continue;
        route.summary += "; with ?limit=N (default 50, at most 500) or Accept: application/json the newest events instead: "
                         "changes and changes of state, with who made them";
        route.handler = [this, stream = route.handler](const Request& req, Response& res, const Principal& who) {
            if (!wantsEventList(req)) return stream(req, res, who);
            sendJson(res, 200, api_.events(req.path_params.at("id"), static_cast<size_t>(intParam(req, "limit", 50, 1, 500))));
        };
    }
    add("POST", "/api/v1/plcs/:id/probe",
        "Read a Modbus TCP device from this PLC's network: identification and up to 64 entries of each area from 0; never writes "
        "({host, port, unit, timeout_ms})", Admin,
        [this, id](const Request& req, Response& res, const Principal&) { sendJson(res, 200, api_.probe(id(req), body(req))); });

    // ── Adoption by a fleet ──
    add("GET", "/api/v1/hello", "What this is: {product, version, plc, needs_setup}, for a fleet adopting it", Public,
        [this](const Request&, Response& res, const Principal&) { sendJson(res, 200, api_.hello()); });
    add("POST", "/api/v1/pairing", "A pairing code a fleet adopts this device with (8 characters, 10 minutes, once)", Admin,
        [this](const Request&, Response& res, const Principal& who) { sendJson(res, 200, api_.pairingCode(&who)); });
    add("POST", "/api/v1/pair", "Trade a pairing code for an admin token ({code, fleet}): what a fleet does to adopt this device", Public,
        [this](const Request& req, Response& res, const Principal&) {
            // Limited like the setup code: per address, wrong codes make it wait
            if (auto wait = auth_.blockedFor(Attempt::Password, req.remote_addr)) {
                throw tooManyAttempts(std::format("too many wrong codes from this address; try again in {} seconds", wait), wait);
            }
            try {
                sendJson(res, 200, api_.pair(body(req), req.remote_addr));
            } catch (ApiError& e) {
                if (e.status == 429) e.retryAfterS = std::max<int64_t>(1, auth_.blockedFor(Attempt::Password, req.remote_addr));
                throw;
            }
        });
    add("DELETE", "/api/v1/pair", "Leave the fleet: revokes the token this request signs in with", Admin,
        [this](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.unpair(bearerToken(req).value_or(""), &who)); });

    // ── Modbus client ──
    add("POST", "/api/v1/modbus/read", "Read from any Modbus TCP device ({host, port, area, address, count})", Admin,
        [this](const Request& req, Response& res, const Principal&) { sendJson(res, 200, api_.modbusRead(body(req))); });
    add("POST", "/api/v1/modbus/write", "Write to any Modbus TCP device ({host, port, area, address, values})", Admin,
        [this](const Request& req, Response& res, const Principal& who) { sendJson(res, 200, api_.modbusWrite(body(req), &who)); });

    if (fleet_) {
        add("GET", "/api/v1/fleet/devices", "The fleet's devices: [{url, plc, online, error, source}]", Viewer,
            [this](const Request&, Response& res, const Principal&) { sendJson(res, 200, fleet_->devices()); });
        add("POST", "/api/v1/fleet/devices", "Adopt a device: {url, code} (its pairing code) or {url, token}", Admin,
            [this](const Request& req, Response& res, const Principal& who) {
                sendJson(res, 201, fleetCall(fleet_->addDevice(body(req), authorOf(&who))));
            });
        add("DELETE", "/api/v1/fleet/devices/:plc", "Remove a device (its token is revoked on it when it is reachable)", Admin,
            [this](const Request& req, Response& res, const Principal& who) {
                sendJson(res, 200, fleetCall(fleet_->removeDevice(req.path_params.at("plc"), authorOf(&who))));
            });
    }

    // A fleet has no PLC of its own: every route about one PLC goes to the device that runs it,
    // checked by the same access rules (the route table) before it leaves the fleet
    if (fleet_) {
        for (Route& route : routes_) {
            if (route.path == "/api/v1/plcs/:id/events") {
                route.handler = [this, path = route.path](const Request& req, Response& res, const Principal& who) {
                    if (wantsEventList(req)) return proxyToDevice(req, res, path, who);
                    streamFromDevice(req, res);
                };
            } else if (route.path.starts_with("/api/v1/plcs/:id")) {
                route.handler = [this, path = route.path](const Request& req, Response& res, const Principal& who) {
                    proxyToDevice(req, res, path, who);
                };
            }
        }
    }
}

}  // namespace simpleplc::web
