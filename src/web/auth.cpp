#include "web/auth.h"

#include <algorithm>
#include <format>

#include <nlohmann/json.hpp>

#include "app/log.h"
#include "runtime/program_store.h"
#include "web/crypto.h"

namespace simpleplc::web {
namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

int64_t epochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string randomHex(size_t bytes) { return crypto::toHex(crypto::randomBytes(bytes)); }

bool validUserName(const std::string& name) {
    return !name.empty() && name.size() <= 64 && std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-' || c == '.' || c == '@';
    });
}

constexpr auto kSessionLifetime = std::chrono::hours(24 * 7);
constexpr size_t kMaxSessions = 1000;
/// Per user: a new session beyond these ends the user's oldest, so nobody can push others out of the table.
constexpr size_t kMaxSessionsPerUser = 20;
/// Wrong passwords for all user names of one address together: guessing many names must not multiply the limit.
constexpr int kMaxLoginFailuresPerAddress = 20;
constexpr auto kFailureWindow = std::chrono::minutes(10);
constexpr auto kBlockTime = std::chrono::seconds(30);
/// Sign-ins checked at once, from all addresses together. A check is a deliberately slow hash (0.2 s of a core
/// here, seconds on a small board): wrong passwords from many addresses must not take the processor from the
/// cycles, or every web worker from the panel. Beyond it a sign-in is asked to come back in a second.
constexpr int kMaxPasswordChecks = 2;
/// A SIMPLEPLC_TOKEN this long cannot be found by trying (the start-up warning asks for it).
constexpr size_t kUnguessableLength = 16;

/// Characters (UTF-8 code points), not bytes, so a limit means what it says.
size_t characters(std::string_view s) {
    return static_cast<size_t>(std::count_if(s.begin(), s.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

/// A setup code as typed: without the spaces around it and in lower case (codes are hex, which has no case).
std::string typedCode(std::string_view code) {
    size_t start = code.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) return {};
    size_t end = code.find_last_not_of(" \t\r\n");
    return lower(code.substr(start, end - start + 1));
}

/// The failure count of one user name from one address. Names are compared as typed elsewhere, but counted
/// without case, so "Admin" and "admin" share one limit; a long junk name counts by its first 64 bytes.
std::string loginKey(const std::string& clientAddress, const std::string& name) {
    return clientAddress + "\n" + lower(std::string_view(name).substr(0, 64));
}

/// Passwords of 8 or more characters that lists of leaked passwords put first; an administrator of
/// a controller must not choose one of them (compared without case).
constexpr std::string_view kCommonPasswords[] = {
    "password", "password1", "password12", "password123", "password!", "passw0rd", "p@ssw0rd", "p@ssword",
    "12345678", "123456789", "1234567890", "12341234", "123123123", "11111111", "00000000", "87654321",
    "88888888", "99999999", "12121212", "1q2w3e4r", "1q2w3e4r5t", "1qaz2wsx", "1qazxsw2", "zaq12wsx",
    "qwertyui", "qwertyuiop", "qwerty12", "qwerty123", "asdfghjk", "asdfghjkl", "zxcvbnm1", "abcdefgh",
    "abcd1234", "abc12345", "abc123456", "a1b2c3d4", "iloveyou", "iloveyou1", "sunshine", "princess",
    "football", "baseball", "superman", "starwars", "trustno1", "whatever", "welcome1", "welcome123",
    "letmein1", "letmein123", "changeme", "changeit", "administrator", "admin123", "admin1234", "adminadmin",
    "rootroot", "root1234", "toortoor", "default1", "guest123", "master12", "mustang1", "michael1",
    "jennifer", "computer", "internet", "monkey12", "dragon12", "shadow12", "secret12", "secret123",
    "test1234", "testtest", "operator", "operator1", "engineer", "simpleplc", "simpleplc1", "plcadmin",
    "plc12345", "scada123", "factory1", "siemens1", "schneider", "raspberry", "raspberrypi",
};

}  // namespace

std::string_view roleName(Role role) { return role == Role::Admin ? "admin" : "viewer"; }

std::optional<Role> parseRole(std::string_view name) {
    if (name == "admin") return Role::Admin;
    if (name == "viewer") return Role::Viewer;
    return std::nullopt;
}

Auth::Auth(std::filesystem::path file, std::string environmentToken)
    : file_(std::move(file)), environmentToken_(std::move(environmentToken)) {}

std::expected<void, std::string> Auth::load() {
    std::lock_guard lock(mutex_);
    users_.clear();
    tokens_.clear();
    std::error_code ec;
    if (std::filesystem::exists(file_, ec)) {
        auto text = runtime::readFile(file_);
        if (!text) return std::unexpected(text.error());
        json j = json::parse(*text, nullptr, false);
        if (!j.is_object()) return std::unexpected(std::format("{} is not valid JSON", file_.string()));
        try {
            for (const auto& u : j.value("users", json::array())) {
                users_.push_back({u.at("name").get<std::string>(),
                                  parseRole(u.value("role", "viewer")).value_or(Role::Viewer),
                                  u.at("salt").get<std::string>(), u.at("hash").get<std::string>(),
                                  u.value("iterations", kIterations), u.value("created", int64_t{0})});
            }
            for (const auto& t : j.value("tokens", json::array())) {
                TokenInfo info{t.at("id").get<std::string>(), t.value("name", ""),
                               parseRole(t.value("role", "viewer")).value_or(Role::Viewer),
                               t.value("created_by", ""), t.value("created", int64_t{0}),
                               t.value("last_used", int64_t{0})};
                if (t.contains("creator_user")) info.creatorUser = t.at("creator_user").get<std::string>();
                tokens_.push_back({info, t.at("hash").get<std::string>()});
            }
        } catch (const json::exception& e) {
            return std::unexpected(std::format("{} is damaged: {}", file_.string(), e.what()));
        }
    }
    if (users_.empty()) setupToken_ = randomHex(4) + "-" + randomHex(4);
    return {};
}

std::expected<void, std::string> Auth::saveLocked() const {
    json users = json::array();
    for (const User& u : users_) {
        users.push_back({{"name", u.name}, {"role", roleName(u.role)}, {"salt", u.salt},
                         {"hash", u.hash}, {"iterations", u.iterations}, {"created", u.createdMs}});
    }
    json tokens = json::array();
    for (const Token& t : tokens_) {
        json token = {{"id", t.info.id}, {"name", t.info.name}, {"role", roleName(t.info.role)},
                      {"created_by", t.info.createdBy}, {"created", t.info.createdMs},
                      {"last_used", t.info.lastUsedMs}, {"hash", t.hash}};
        if (t.info.creatorUser) token["creator_user"] = *t.info.creatorUser;
        tokens.push_back(token);
    }
    json j = {{"version", 1}, {"users", users}, {"tokens", tokens}};
    auto ok = runtime::writeFileAtomic(file_, j.dump(2) + "\n");
    if (ok) {
        std::error_code ec;
        std::filesystem::permissions(file_, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::replace, ec);
        lastUsedDirty_ = false;  // the file holds every token's last_used now
    }
    return ok;
}

void Auth::flush(bool force) {
    std::lock_guard lock(mutex_);
    if (!lastUsedDirty_) return;
    auto now = Clock::now();
    if (!force && now - lastUsedSavedAt_ < kLastUsedSaveInterval) return;
    lastUsedSavedAt_ = now;
    (void)saveLocked();  // a failure is tried again at the next flush
}

std::optional<std::string> Auth::checkPassword(const std::string& password, const std::string& user) {
    size_t length = characters(password);
    if (length < 8) return "the password must have at least 8 characters";
    if (length > 256) return "the password is too long (at most 256 characters)";
    if (password.find_first_not_of(" \t") == std::string::npos) return "the password must not be only spaces";
    std::string low = lower(password);
    if (low == lower(user)) return "the password must not be the user name";
    if (std::all_of(password.begin(), password.end(), [&](char c) { return c == password[0]; })) {
        return "the password must not repeat one character";
    }
    bool sequence = true;  // 23456789, abcdefgh, 98765432
    for (int step : {1, -1}) {
        sequence = true;
        for (size_t i = 1; i < low.size() && sequence; i++) sequence = low[i] - low[i - 1] == step;
        if (sequence) break;
    }
    if (sequence || std::find(std::begin(kCommonPasswords), std::end(kCommonPasswords), low) != std::end(kCommonPasswords)) {
        return "this password is one of the most common ones, which are tried first; choose another";
    }
    return std::nullopt;
}

Auth::User Auth::makeUser(const std::string& name, const std::string& password, Role role) {
    std::vector<uint8_t> salt = crypto::randomBytes(16);
    crypto::Digest hash = crypto::pbkdf2Sha256(password, salt, kIterations);
    return {name, role, crypto::toHex(salt), crypto::toHex(hash), kIterations, epochMs()};
}

bool Auth::verify(const User& user, const std::string& password) {
    std::vector<uint8_t> salt = crypto::fromHex(user.salt);
    crypto::Digest hash = crypto::pbkdf2Sha256(password, salt, user.iterations);
    return crypto::constantTimeEqual(crypto::toHex(hash), user.hash);
}

bool Auth::needsSetup() const {
    std::lock_guard lock(mutex_);
    return users_.empty();
}

std::string Auth::setupToken() const {
    std::lock_guard lock(mutex_);
    return users_.empty() ? setupToken_ : std::string();
}

std::expected<std::string, AuthError> Auth::setup(std::string_view setupToken, const std::string& user,
                                                  const std::string& password, const std::string& clientAddress) {
    if (!validUserName(user)) return std::unexpected(AuthError(AuthError::Invalid, "the user name may use letters, digits and _ - . @"));
    if (auto problem = checkPassword(password, user)) return std::unexpected(AuthError(AuthError::Invalid, *problem));
    // Check the code before the slow hash, so anonymous requests cannot burn CPU
    {
        std::lock_guard lock(mutex_);
        if (SetupCodeCheck check = checkSetupCodeLocked(setupToken, clientAddress); check.result != SetupCodeCheck::Ok) {
            AuthError::Kind kind = check.result == SetupCodeCheck::Done      ? AuthError::Done
                                   : check.result == SetupCodeCheck::Blocked ? AuthError::Blocked
                                                                             : AuthError::Wrong;
            return std::unexpected(AuthError(kind, check.message, blockedForLocked(Attempt::Password, clientAddress)));
        }
    }
    User created = makeUser(user, password, Role::Admin);  // slow; outside the lock

    std::lock_guard lock(mutex_);
    if (!users_.empty()) return std::unexpected(AuthError(AuthError::Done, "setup is already done"));  // a parallel request won
    users_.push_back(created);
    if (auto ok = saveLocked(); !ok) {
        users_.clear();
        return std::unexpected(AuthError(AuthError::Invalid, ok.error()));
    }
    setupToken_.clear();
    log::write(log::Level::Info, "web", "", std::format("administrator '{}' created", user));
    return newSessionLocked(created);
}

Auth::SetupCodeCheck Auth::checkSetupCode(std::string_view setupToken, const std::string& clientAddress) {
    std::lock_guard lock(mutex_);
    return checkSetupCodeLocked(setupToken, clientAddress);
}

Auth::SetupCodeCheck Auth::checkSetupCodeLocked(std::string_view setupToken, const std::string& clientAddress) {
    if (!users_.empty()) return {SetupCodeCheck::Done, "setup is already done"};
    // One limit for checking and for setting up: checking first must not allow guessing faster
    if (auto wait = blockedForLocked(Attempt::Password, clientAddress)) {
        return {SetupCodeCheck::Blocked, std::format("too many failed attempts; try again in {} seconds", wait)};
    }
    // As a person types it from the console: any case, spaces around it
    if (!crypto::constantTimeEqual(typedCode(setupToken), setupToken_)) {
        recordFailureLocked(Attempt::Password, clientAddress);
        return {SetupCodeCheck::Wrong, kWrongSetupCode};
    }
    return {SetupCodeCheck::Ok, {}};
}

std::string Auth::newSessionLocked(const User& user) {
    auto now = Clock::now();
    std::erase_if(sessions_, [&](const auto& s) { return s.second.expires < now; });
    // A full table (or a user's full share of it) ends that user's oldest session: signing in again and again
    // must never sign anyone else out. Only many users together can fill it; then the oldest of all goes
    auto oldest = [&](bool sameUser) {
        auto found = sessions_.end();
        for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
            if (sameUser && it->second.user != user.name) continue;
            if (found == sessions_.end() || it->second.expires < found->second.expires) found = it;
        }
        return found;
    };
    size_t theirs = static_cast<size_t>(std::count_if(sessions_.begin(), sessions_.end(), [&](const auto& s) { return s.second.user == user.name; }));
    if (theirs >= kMaxSessionsPerUser || (sessions_.size() >= kMaxSessions && theirs > 0)) {
        sessions_.erase(oldest(true));
    } else if (sessions_.size() >= kMaxSessions) {
        sessions_.erase(oldest(false));
    }
    std::string id = randomHex(32);
    sessions_[id] = {user.name, user.role, now + kSessionLifetime};
    return id;
}

int64_t Auth::blockedForLocked(Attempt kind, const std::string& clientAddress) {
    auto it = failures_.find({kind, clientAddress});
    auto now = Clock::now();
    if (it == failures_.end() || it->second.blockedUntil <= now) return 0;
    return std::chrono::duration_cast<std::chrono::seconds>(it->second.blockedUntil - now).count() + 1;
}

int Auth::limitFor(Attempt kind) {
    // Generated tokens cannot be guessed; the limit protects a short SIMPLEPLC_TOKEN
    return kind == Attempt::Token ? 10 : 5;
}

void Auth::recordFailureLocked(Attempt kind, const std::string& clientAddress) {
    recordFailureLocked({kind, clientAddress, limitFor(kind)});
}

void Auth::recordFailureLocked(const Limit& limit) {
    auto now = Clock::now();
    if (failures_.size() > 10000) {
        std::erase_if(failures_, [&](const auto& f) {
            return now - f.second.first > kFailureWindow && f.second.blockedUntil <= now && f.second.inFlight == 0;
        });
    }
    Failures& f = failures_[{limit.kind, limit.key}];
    if (now - f.first > kFailureWindow) {
        f.count = 0;
        f.first = now;
    }
    if (++f.count >= limit.most) {
        f.blockedUntil = now + kBlockTime;
        f.count = 0;
    }
}

std::optional<AuthError> Auth::beginAttemptLocked(const std::vector<Limit>& limits, const std::string& blockedMessage) {
    for (const Limit& l : limits) {
        if (auto wait = blockedForLocked(l.kind, l.key)) {
            return AuthError(AuthError::Blocked, std::format("{}; try again in {} seconds", blockedMessage, wait), wait);
        }
    }
    auto now = Clock::now();
    for (const Limit& l : limits) {
        auto it = failures_.find({l.kind, l.key});
        if (it == failures_.end()) continue;
        int failed = now - it->second.first > kFailureWindow ? 0 : it->second.count;
        // The checks running now may all fail: together with the failures so far they must stay within the limit
        if (failed + it->second.inFlight >= l.most) {
            return AuthError(AuthError::Busy, "too many attempts are being checked at once; try again in a moment", 1);
        }
    }
    for (const Limit& l : limits) {
        Failures& f = failures_[{l.kind, l.key}];
        if (f.count == 0 && f.inFlight == 0) f.first = now;
        f.inFlight++;
    }
    return std::nullopt;
}

void Auth::endAttemptLocked(const std::vector<Limit>& limits, bool failed) {
    for (const Limit& l : limits) {
        auto it = failures_.find({l.kind, l.key});
        if (it != failures_.end() && it->second.inFlight > 0) it->second.inFlight--;
    }
    if (failed) {
        for (const Limit& l : limits) recordFailureLocked(l);
        return;
    }
    // Success clears only its own count (one user name from one address): another name's failures stay counted
    if (!limits.empty()) {
        auto it = failures_.find({limits.front().kind, limits.front().key});
        if (it != failures_.end() && it->second.inFlight == 0 && it->second.blockedUntil <= Clock::now()) failures_.erase(it);
        else if (it != failures_.end()) it->second.count = 0;
    }
}

int64_t Auth::blockedFor(Attempt kind, const std::string& clientAddress) {
    std::lock_guard lock(mutex_);
    return blockedForLocked(kind, clientAddress);
}

void Auth::recordFailure(Attempt kind, const std::string& clientAddress) {
    std::lock_guard lock(mutex_);
    recordFailureLocked(kind, clientAddress);
}

std::expected<std::string, AuthError> Auth::login(const std::string& name, const std::string& password,
                                                  const std::string& clientAddress) {
    // This name from this address, and every name from this address together
    std::vector<Limit> limits = {{Attempt::Login, loginKey(clientAddress, name), limitFor(Attempt::Login)},
                                 {Attempt::Login, clientAddress, kMaxLoginFailuresPerAddress}};
    std::optional<User> user;
    {
        std::lock_guard lock(mutex_);
        if (passwordChecks_ >= kMaxPasswordChecks) {
            return std::unexpected(AuthError(AuthError::Busy, "too many sign-ins are being checked at once; try again in a moment", 1));
        }
        if (auto refused = beginAttemptLocked(limits, "too many failed attempts")) return std::unexpected(*refused);
        passwordChecks_++;
        for (const User& u : users_) {
            if (u.name == name) user = u;
        }
    }
    // Its place is given back however the check ends
    struct Checking {
        Auth& auth;
        ~Checking() {
            std::lock_guard lock(auth.mutex_);
            auth.passwordChecks_--;
        }
    } checking{*this};

    // Hash even for unknown users so the response time does not reveal which names exist
    bool ok = user ? verify(*user, password)
                   : (verify(User{"", Role::Viewer, "00", std::string(64, '0'), kIterations, 0}, password), false);

    std::lock_guard lock(mutex_);
    endAttemptLocked(limits, !ok);
    if (!ok) {
        std::string who = validUserName(name) ? std::format("'{}'", name) : std::string("an invalid user name");
        log::write(log::Level::Warn, "web", "", std::format("failed login for {} from {}", who, clientAddress));
        return std::unexpected(AuthError(AuthError::Wrong, "wrong user name or password"));
    }
    return newSessionLocked(*user);
}

void Auth::logout(const std::string& session) {
    std::lock_guard lock(mutex_);
    sessions_.erase(session);
}

std::optional<Principal> Auth::session(const std::string& session) {
    if (session.empty()) return std::nullopt;
    std::lock_guard lock(mutex_);
    auto it = sessions_.find(session);
    if (it == sessions_.end()) return std::nullopt;
    if (it->second.expires < Clock::now()) {
        sessions_.erase(it);
        return std::nullopt;
    }
    // The user may have been removed or demoted since login
    for (const User& u : users_) {
        if (u.name == it->second.user) return Principal{u.name, u.role, false, session, {}, u.name};
    }
    sessions_.erase(it);
    return std::nullopt;
}

std::optional<Principal> Auth::token(std::string_view bearer) {
    if (bearer.empty()) return std::nullopt;
    if (!environmentToken_.empty() && crypto::constantTimeEqual(bearer, environmentToken_)) {
        return Principal{"SIMPLEPLC_TOKEN", Role::Admin, true, {}, {}};
    }
    std::string hash = crypto::toHex(crypto::sha256(bearer));
    std::lock_guard lock(mutex_);
    for (Token& t : tokens_) {
        if (crypto::constantTimeEqual(hash, t.hash)) {
            // In memory only: a fleet polls every second with its token, and the request path must not wait
            // for a file write under this lock; flush() writes it once a minute and at shutdown
            t.info.lastUsedMs = epochMs();
            lastUsedDirty_ = true;
            // Whose it is, as removeUser decides it (a token from before creators were recorded: the one it names)
            return Principal{t.info.name, t.info.role, true, {}, {}, t.info.creatorUser ? *t.info.creatorUser : t.info.createdBy};
        }
    }
    return std::nullopt;
}

bool Auth::unguessable(std::string_view bearer) const {
    if (!environmentToken_.empty() && crypto::constantTimeEqual(bearer, environmentToken_)) {
        return environmentToken_.size() >= kUnguessableLength;
    }
    return bearer.starts_with("spl_") && bearer.size() >= 52;  // generated: 192 random bits
}

std::vector<UserInfo> Auth::users() const {
    std::lock_guard lock(mutex_);
    std::vector<UserInfo> out;
    for (const User& u : users_) out.push_back({u.name, u.role, u.createdMs});
    return out;
}

std::expected<void, AuthError> Auth::addUser(const std::string& name, const std::string& password, Role role) {
    if (!validUserName(name)) return std::unexpected(AuthError(AuthError::Invalid, "the user name may use letters, digits and _ - . @"));
    if (auto problem = checkPassword(password, name)) return std::unexpected(AuthError(AuthError::Invalid, *problem));
    User user = makeUser(name, password, role);
    std::lock_guard lock(mutex_);
    for (const User& u : users_) {
        if (u.name == name) {
            return std::unexpected(AuthError(AuthError::Exists, std::format("user '{}' already exists; choose another name, or change "
                                                                            "that user's password", name)));
        }
    }
    users_.push_back(user);
    if (auto ok = saveLocked(); !ok) {
        users_.pop_back();
        return std::unexpected(AuthError(AuthError::Invalid, ok.error()));
    }
    return {};
}

std::expected<std::vector<TokenInfo>, AuthError> Auth::removeUser(const std::string& name) {
    std::lock_guard lock(mutex_);
    auto it = std::find_if(users_.begin(), users_.end(), [&](const User& u) { return u.name == name; });
    if (it == users_.end()) return std::unexpected(AuthError(AuthError::NotFound, std::format("no user named '{}'", name)));
    auto admins = std::count_if(users_.begin(), users_.end(), [](const User& u) { return u.role == Role::Admin; });
    if (it->role == Role::Admin && admins == 1) {
        return std::unexpected(AuthError(AuthError::Invalid, "the last administrator cannot be removed; make another user an "
                                                             "administrator first"));
    }
    users_.erase(it);
    std::erase_if(sessions_, [&](const auto& s) { return s.second.user == name; });
    // Removing a person ends their access, including the tokens they created (a token created before the
    // creator was recorded goes with the user it names as its creator)
    std::vector<TokenInfo> revoked;
    std::erase_if(tokens_, [&](const Token& t) {
        bool theirs = t.info.creatorUser ? *t.info.creatorUser == name : t.info.createdBy == name;
        if (theirs) revoked.push_back(t.info);
        return theirs;
    });
    if (auto ok = saveLocked(); !ok) return std::unexpected(AuthError(AuthError::Invalid, ok.error()));
    log::write(log::Level::Info, "web", "", std::format("user '{}' removed{}", name,
                                                         revoked.empty() ? "" : std::format(" with {} token(s)", revoked.size())));
    return revoked;
}

std::expected<void, AuthError> Auth::setPassword(const std::string& name, const std::string& password,
                                                 const std::string& keepSession,
                                                 const std::optional<std::string>& currentPassword) {
    {
        std::lock_guard lock(mutex_);
        if (std::none_of(users_.begin(), users_.end(), [&](const User& u) { return u.name == name; })) {
            return std::unexpected(AuthError(AuthError::NotFound, std::format("no user named '{}'", name)));
        }
    }
    if (auto problem = checkPassword(password, name)) return std::unexpected(AuthError(AuthError::Invalid, *problem));
    if (currentPassword) {
        // Re-authentication: an unattended session must not be able to lock the owner out. Limited like
        // logins (per user), so a stolen session cannot try passwords here instead
        std::optional<User> user;
        std::vector<Limit> limits = {{Attempt::Password, "user:" + name, limitFor(Attempt::Password)}};
        {
            std::lock_guard lock(mutex_);
            if (auto refused = beginAttemptLocked(limits, "too many wrong current passwords")) return std::unexpected(*refused);
            for (const User& u : users_) {
                if (u.name == name) user = u;
            }
        }
        bool ok = user && verify(*user, *currentPassword);
        std::lock_guard lock(mutex_);
        endAttemptLocked(limits, !ok);
        if (!user) return std::unexpected(AuthError(AuthError::NotFound, std::format("no user named '{}'", name)));
        if (!ok) return std::unexpected(AuthError(AuthError::Wrong, "the current password is not correct"));
    }
    std::vector<uint8_t> salt = crypto::randomBytes(16);
    std::string hash = crypto::toHex(crypto::pbkdf2Sha256(password, salt, kIterations));
    std::lock_guard lock(mutex_);
    for (User& u : users_) {
        if (u.name == name) {
            u.salt = crypto::toHex(salt);
            u.hash = hash;
            u.iterations = kIterations;
            // Whoever knew the old password is signed out
            std::erase_if(sessions_, [&](const auto& s) { return s.second.user == name && s.first != keepSession; });
            if (auto ok = saveLocked(); !ok) return std::unexpected(AuthError(AuthError::Invalid, ok.error()));
            return {};
        }
    }
    return std::unexpected(AuthError(AuthError::NotFound, std::format("no user named '{}'", name)));
}

std::vector<TokenInfo> Auth::tokens() const {
    std::lock_guard lock(mutex_);
    std::vector<TokenInfo> out;
    for (const Token& t : tokens_) out.push_back(t.info);
    return out;
}

std::expected<std::pair<TokenInfo, std::string>, std::string> Auth::createToken(const std::string& name, Role role,
                                                                               const std::string& createdBy,
                                                                               const std::string& creatorUser) {
    if (name.empty() || characters(name) > 64) return std::unexpected("give the token a name (at most 64 characters)");
    if (std::any_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; })) {
        return std::unexpected("the token name must not hold control characters");
    }
    std::string secret = "spl_" + randomHex(24);
    TokenInfo info{"tok_" + randomHex(4), name, role, createdBy, epochMs(), 0, creatorUser};
    std::lock_guard lock(mutex_);
    if (tokens_.size() >= 100) return std::unexpected("at most 100 tokens; revoke unused ones first");
    tokens_.push_back({info, crypto::toHex(crypto::sha256(secret))});
    if (auto ok = saveLocked(); !ok) {
        tokens_.pop_back();
        return std::unexpected(ok.error());
    }
    return std::pair{info, secret};
}

Auth::PairingCode Auth::newPairingCode(const std::string& createdBy, const std::string& owner) {
    // 32 symbols without look-alikes: a random byte's low 5 bits pick one uniformly (40 bits in all)
    static constexpr std::string_view kAlphabet = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    std::string code;
    for (uint8_t b : crypto::randomBytes(8)) code += kAlphabet[b & 31u];
    std::lock_guard lock(mutex_);
    pairing_ = {code, epochMs() + std::chrono::duration_cast<std::chrono::milliseconds>(kPairingValidity).count(), createdBy, owner};
    return pairing_;
}

std::expected<std::pair<TokenInfo, std::string>, std::pair<int, std::string>> Auth::pair(std::string_view code, const std::string& fleet,
                                                                                          const std::string& clientAddress) {
    bool plain = !fleet.empty() && fleet.size() <= 58 && std::all_of(fleet.begin(), fleet.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    });
    if (!plain) return std::unexpected(std::pair{422, std::string("fleet must be the fleet's name: 1-58 letters, digits, _ - and .")});
    // As typed: any case, with spaces or dashes between the groups
    std::string given;
    for (char c : code) {
        if (c == ' ' || c == '-') continue;
        given += (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
    }
    PairingCode used;
    {
        std::lock_guard lock(mutex_);
        if (auto wait = blockedForLocked(Attempt::Password, clientAddress)) {
            return std::unexpected(std::pair{429, std::format("too many wrong pairing codes; try again in {} seconds", wait)});
        }
        bool valid = !pairing_.code.empty() && epochMs() < pairing_.expiresMs && crypto::constantTimeEqual(given, pairing_.code);
        if (!valid) {
            recordFailureLocked(Attempt::Password, clientAddress);
            return std::unexpected(std::pair{403, std::string("the pairing code is not correct or has expired; create a new one on the "
                                                              "device (its panel, or POST /api/v1/pairing)")});
        }
        used = pairing_;
        pairing_ = {};  // once
    }
    // The fleet's token belongs to whoever made the code: removing that user ends the fleet's access too
    auto created = createToken("fleet:" + fleet, Role::Admin,
                               used.createdBy.empty() ? std::string("pairing") : std::format("{} (pairing code)", used.createdBy), used.owner);
    if (!created) return std::unexpected(std::pair{422, created.error()});
    return *created;
}

std::expected<TokenInfo, std::string> Auth::revokeBearer(std::string_view bearer) {
    if (!environmentToken_.empty() && crypto::constantTimeEqual(bearer, environmentToken_)) {
        return std::unexpected("this is SIMPLEPLC_TOKEN, set in the environment: it cannot be revoked here");
    }
    std::string hash = crypto::toHex(crypto::sha256(bearer));
    std::lock_guard lock(mutex_);
    for (auto it = tokens_.begin(); it != tokens_.end(); ++it) {
        if (!crypto::constantTimeEqual(hash, it->hash)) continue;
        TokenInfo info = it->info;
        tokens_.erase(it);
        if (auto ok = saveLocked(); !ok) return std::unexpected(ok.error());
        return info;
    }
    return std::unexpected("not a stored API token");
}

std::expected<void, std::string> Auth::revokeToken(const std::string& id) {
    std::lock_guard lock(mutex_);
    auto removed = std::erase_if(tokens_, [&](const Token& t) { return t.info.id == id; });
    if (removed == 0) return std::unexpected(std::format("no token with id '{}'", id));
    return saveLocked();
}

}  // namespace simpleplc::web
