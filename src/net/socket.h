#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <poll.h>
#include <sys/socket.h>
#endif

/**
 * The only place that knows about the differences between POSIX and Windows
 * sockets. Everything else uses these helpers.
 */
namespace simpleplc::net {

#ifdef _WIN32
using socket_t = SOCKET;
using PollFd = WSAPOLLFD;
inline constexpr socket_t kInvalidSocket = INVALID_SOCKET;
#else
using socket_t = int;
using PollFd = pollfd;
inline constexpr socket_t kInvalidSocket = -1;
#endif

/// Owns a socket and closes it on destruction.
class Socket {
public:
    Socket() = default;
    explicit Socket(socket_t fd) : fd_(fd) {}
    ~Socket() { close(); }
    Socket(Socket&& other) noexcept : fd_(other.release()) {}
    Socket& operator=(Socket&& other) noexcept;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    socket_t get() const { return fd_; }
    explicit operator bool() const { return fd_ != kInvalidSocket; }
    socket_t release();
    void close();

private:
    socket_t fd_ = kInvalidSocket;
};

/// Starts the socket library (Windows); safe to call repeatedly.
void initialize();

int lastError();
std::string errorText(int error);
bool isWouldBlock(int error);
bool isInterrupted(int error);
/// The process or the system has no file descriptors (or socket buffers) left: EMFILE, ENFILE, ENOBUFS, ENOMEM.
bool isOutOfDescriptors(int error);
/// accept() failed for that one connection only (the client reset or aborted it first): the next is accepted at once.
bool isConnectionAborted(int error);
/// How many files the process may have open (its soft limit), or 0 when unknown or unlimited.
uint64_t openFileLimit();

struct NetError {
    std::string message;
    bool permissionDenied = false;
    bool addressInUse = false;
};

/// Listening, non-blocking TCP socket. `host` may be an IPv4/IPv6 address, a host
/// name or empty/"0.0.0.0" for all IPv4 interfaces ("::" for IPv4 and IPv6).
std::expected<Socket, NetError> listenTcp(const std::string& host, uint16_t port, int backlog);

/// One address of a host, ready for connect().
struct Endpoint {
    sockaddr_storage address{};
    socklen_t length = 0;
    int family = 0;
    int socktype = 0;
    int protocol = 0;
};

/**
 * Looks host names up without blocking the caller longer than it allows. getaddrinfo() cannot be
 * cancelled and may take seconds (a ".local" name waits for multicast DNS, an unreachable DNS server
 * for its retries), so it runs on a thread of its own and the caller waits for it in slices it can end:
 * a lookup that outlasts the wait goes on in the background, and its answer is there for the next call.
 * Numeric addresses need no lookup. One lookup at a time. Not thread-safe; one per client.
 */
class Resolver {
public:
    Resolver();
    ~Resolver();
    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;

    /// The addresses of `host`, waiting until `deadline` at most and asking `keepWaiting` (when given)
    /// every few milliseconds; false from it gives up ("cancelled").
    std::expected<std::vector<Endpoint>, std::string> resolve(const std::string& host, uint16_t port,
                                                              std::chrono::steady_clock::time_point deadline,
                                                              const std::function<bool()>& keepWaiting = {});

    struct Lookup;  ///< one lookup in flight, shared by everyone asking for the same name meanwhile

private:
    std::shared_ptr<Lookup> pending_;  // shared with its thread, which may outlive this object
};

/// Connects to the first of `endpoints` that accepts within `timeout`; the returned socket is
/// non-blocking with TCP_NODELAY set. While it waits, `keepWaiting` (when given) is asked every few
/// milliseconds; false gives up. `host` and `port` name the device in messages.
std::expected<Socket, std::string> connectTcp(const std::vector<Endpoint>& endpoints, const std::string& host,
                                              uint16_t port, std::chrono::milliseconds timeout,
                                              const std::function<bool()>& keepWaiting = {});

/// The same for a host name or address: the lookup and the connection each take `timeout` at most.
std::expected<Socket, std::string> connectTcp(const std::string& host, uint16_t port,
                                              std::chrono::milliseconds timeout,
                                              const std::function<bool()>& keepWaiting = {});

/// How often a wait that can be interrupted asks whether to go on, in milliseconds.
inline constexpr int kWaitSliceMs = 5;

/// Accepts one pending connection; an empty Socket when there is none (see lastError()).
Socket accept(socket_t listener);

bool setNonBlocking(socket_t fd);
void setNoDelay(socket_t fd);
uint16_t localPort(socket_t fd);
/// "address:port" of the remote end, IPv6 in brackets.
std::string peerName(socket_t fd);

/// send() without SIGPIPE; returns bytes sent or -1.
long sendSome(socket_t fd, const uint8_t* data, size_t size);
/// recv(); returns bytes read, 0 on orderly close, -1 on error.
long recvSome(socket_t fd, uint8_t* data, size_t size);

int poll(PollFd* fds, size_t count, int timeoutMs);

/// Whether `port` can currently be bound on `host` (used to pick free ports).
bool portAvailable(const std::string& host, uint16_t port);

/// This machine's address on the local network (for URLs to show the user), or "localhost".
std::string primaryAddress();

/// This machine's host name (a container's name inside Docker), or empty.
std::string hostname();

}  // namespace simpleplc::net
