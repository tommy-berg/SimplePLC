#pragma once
#include <atomic>
#include <chrono>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "web/api_service.h"
#include "web/auth.h"
#include "web/fleet.h"
#include "web/mcp.h"

namespace httplib {
class Server;
struct Request;
struct Response;
}  // namespace httplib

namespace simpleplc::web {

class GuardedServer;

/// How the web server admits connections, so slow or idle clients cannot take every worker. A connection
/// waits for its request line and headers in one gate thread, without a worker; only a complete request
/// goes to a worker. The defaults are the product's; tests use shorter times.
struct ConnectionLimits {
    /// The request line and all headers must arrive within this, from the connection (or, on a kept-alive
    /// connection, from the previous answer). Then 408, or a silent close when nothing came.
    std::chrono::milliseconds headers{10000};
    /// From complete headers until the route's handler starts (the body is read in between); then the
    /// connection is closed. A handler (a live stream, a long probe) has no deadline of its own.
    std::chrono::milliseconds body{60000};
    /// Connections of one address that have not reached a handler (waiting or sending). When they are all in use,
    /// that address's oldest connection that has sent nothing is closed to make room; if none has, 503 busy.
    /// Well under the overall limit below, so a few addresses cannot fill it with slow requests.
    int perAddress = 24;
    /// Connections of all addresses waiting for their headers. When full, the oldest one that has sent nothing
    /// (of any address) is closed to make room, so idle sockets never keep a request out; if none has, 503 busy.
    int waiting = 128;
    /// Only a connection that has sent nothing for this long is closed to make room: a younger one may only not
    /// have sent its request yet (a client sends it at once, a loaded one a little later).
    std::chrono::milliseconds idleGrace{1000};
    /// Of one address, complete requests whose body is still being read by a worker; further ones of that
    /// address wait in the gate until one is read.
    int bodiesPerAddress = 8;
    /// Worker threads at most: live streams (at most 32) and slow handlers leave the others for requests.
    int workers = 96;
};

/**
 * HTTP server for the web panel (embedded files), the REST API under /api/v1
 * and the MCP endpoint /mcp. Live data uses Server-Sent Events.
 *
 * With a fleet, the same API covers the PLCs of many devices: everything under
 * /api/v1/plcs/{id} goes to the device that runs that PLC.
 */
class WebServer {
public:
    WebServer(ApiService& api, Auth& auth, McpServer& mcp, Fleet* fleet = nullptr);
    ~WebServer();
    WebServer(const WebServer&) = delete;
    WebServer& operator=(const WebServer&) = delete;

    /// Listens on `listen:port`; when the port is busy and `tryNext`, on the next free one (up to +10).
    /// Port 0: any free port (tests). Returns the port it listens on.
    std::expected<int, std::string> start(const std::string& listen, int port, bool tryNext);
    void stop();
    /// Before start(): other limits for admitting connections than the defaults.
    void setConnectionLimits(const ConnectionLimits& limits) { limits_ = limits; }

    /// Whether a browser Origin (scheme://host[:port]) names this device itself: localhost, a loopback address,
    /// one of the device's own addresses or its host name. /mcp refuses other origins: a page of another site
    /// that a DNS name rebinds to this device has an Origin of its own name, not this device's.
    static bool isOwnOrigin(std::string_view origin);

    enum class Access { Public, Viewer, Admin };
    using Handler = std::function<void(const httplib::Request&, httplib::Response&, const Principal&)>;
    struct Route {
        std::string method;
        std::string path;     ///< cpp-httplib pattern, e.g. /api/v1/plcs/:id
        std::string summary;
        Access access;
        Handler handler;
    };

private:
    void addRoutes();
    void registerRoutes();
    /// Throws ApiError 429 while the client is blocked after too many wrong tokens.
    std::optional<Principal> authenticate(const httplib::Request& req, bool& viaCookie);
    /// For live streams: re-checks the request's credentials, so a revoked token, a deleted
    /// user or a changed password ends the stream.
    std::function<bool()> stillAuthorized(const httplib::Request& req);
    void serveFile(const httplib::Request& req, httplib::Response& res, std::string path);
    void streamPlc(const std::string& id, httplib::Response& res, std::function<bool()> authorized);
    void streamEvents(httplib::Response& res, uint64_t sinceSeq, std::function<bool()> authorized);
    void handleMcp(const httplib::Request& req, httplib::Response& res);
    /// Fleet: passes a request about one PLC (matched by `route`) to its device and the answer back.
    /// Relays a request about one PLC to its device, saying who asked (`who`, for the device's events).
    void proxyToDevice(const httplib::Request& req, httplib::Response& res, const std::string& route, const Principal& who);
    /// Fleet: pipes a PLC's live events from its device.
    void streamFromDevice(const httplib::Request& req, httplib::Response& res);
    /// Takes one of the kMaxStreams places for a live stream, or throws 503 busy; the stream gives it back.
    void takeStreamSlot();
    /// A new httplib server with the routes and limits (one per port tried: a failed bind decommissions one).
    void newServer();
    nlohmann::json plcList() const;
    nlohmann::json openApi() const;

    ApiService& api_;
    Auth& auth_;
    McpServer& mcp_;
    Fleet* fleet_;
    std::unique_ptr<GuardedServer> server_;
    ConnectionLimits limits_;
    std::vector<Route> routes_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
    std::atomic<int> streams_{0};
};

}  // namespace simpleplc::web
