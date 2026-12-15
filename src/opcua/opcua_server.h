#pragma once
#include <atomic>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "app/log.h"
#include "core/process_image.h"
#include "net/socket.h"

struct UA_Server;

namespace simpleplc::opcua {

/// The open62541 version SimplePLC was built with, e.g. "v1.5.11".
const char* libraryVersion();

/**
 * OPC UA server for one process image.
 *
 * Every tag is a variable (ns=1;s=<tag name>) inside a folder named after the
 * PLC. Variables are data sources: reads and writes go straight to the process
 * image, so OPC UA always shows the current value and needs no polling. Coils
 * and holding registers are writable, the input areas read-only.
 *
 * The tag table may change while the server runs; the address space follows
 * within one event-loop iteration. Reads and writes look the tag up by name in
 * the image, under its lock, so until then they still go where the tag is now
 * (refused when it is gone, has another type or is in an input area now). A
 * link's read tag is served with status Uncertain_LastUsableValue while the
 * link's device does not answer. The address space is the tag table's: no
 * client may add or delete nodes or references (Bad_UserAccessDenied).
 *
 * Sessions: at most kMaxSessions, and none outlives its client's last request by
 * more than kMaxSessionTimeoutMs, whatever timeout the client asks for.
 *
 * Every client is anonymous, so what clients may make the server keep is bounded too:
 * subscriptions, monitored items, their queues, message sizes and the nodes per request
 * (Options; a request past them is refused with BadTooMany...).
 */
class Server {
public:
    static constexpr uint16_t kMaxSessions = 100;
    /// The longest session timeout granted, whatever a client asks for.
    static constexpr double kMaxSessionTimeoutMs = 60000.0;
    static constexpr uint32_t kMaxSubscriptionsPerSession = 20;
    static constexpr uint32_t kMaxSubscriptions = 500;
    /// Monitored items of all sessions together (about 600 bytes each, with their queues of at most kMaxQueueSize).
    static constexpr uint32_t kMaxMonitoredItems = 50000;
    static constexpr uint32_t kMaxQueueSize = 10;
    static constexpr uint32_t kMaxMessageBytes = 4u * 1024 * 1024;
    /// Nodes in one Read, Write, Browse, RegisterNodes, TranslateBrowsePaths or CreateMonitoredItems request.
    static constexpr uint32_t kMaxNodesPerRequest = 10000;

    struct Options {
        std::string listen = "0.0.0.0";
        uint16_t port = 4840;  ///< 0 picks a free port
        std::string plcId;
        std::string name = "SimplePLC";
        std::string applicationUri = "urn:simpleplc";
        uint16_t maxSessions = kMaxSessions;
        double maxSessionTimeoutMs = kMaxSessionTimeoutMs;
        uint32_t maxSubscriptionsPerSession = kMaxSubscriptionsPerSession;
        uint32_t maxSubscriptions = kMaxSubscriptions;
        uint32_t maxMonitoredItems = kMaxMonitoredItems;
        uint32_t maxQueueSize = kMaxQueueSize;
        uint32_t maxMessageBytes = kMaxMessageBytes;
        uint32_t maxNodesPerRequest = kMaxNodesPerRequest;
    };

    struct Stats {
        bool listening = false;
        uint16_t port = 0;
        size_t sessions = 0;
        size_t variables = 0;
    };

    Server(ProcessImage& image, log::Scope log);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    std::expected<uint16_t, net::NetError> start(const Options& options);
    void stop();
    Stats stats() const;

    // For the open62541 callbacks
    struct Variable;
    ProcessImage& image() { return image_; }

private:
    void run();
    void syncTags();
    bool addVariable(const TagDef& tag);
    void removeVariable(const std::string& name);

    ProcessImage& image_;
    log::Scope log_;
    Options options_;
    UA_Server* server_ = nullptr;
    std::thread thread_;
    std::atomic<bool> running_{false};
    uint64_t syncedTagsVersion_ = UINT64_MAX;
    std::map<std::string, std::unique_ptr<Variable>> variables_;  // event-loop thread only
    std::atomic<size_t> variableCount_{0};
    std::atomic<size_t> sessions_{0};
    std::atomic<uint16_t> port_{0};
};

}  // namespace simpleplc::opcua
