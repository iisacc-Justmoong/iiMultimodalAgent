#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include <iiSDKCore/Process/Process.h>
#include <iiSDKCore/Core/Text/Uri.h>
#include <openssl/rand.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <AgentText.h>
#include <RequestId.h>
#include <iiFileProviderStorage.h>
#include <iiMultimodalAgent/mcp/LocalApplications.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace iiMultimodalAgent::mcp {
namespace {
constexpr int recordLimit = 65536;
constexpr int scanLimit = 4096;
bool validIdentity(const LocalApplicationIdentity& identity) {
    static const agent_text::Pattern id(agent_text::anchor("[A-Za-z][A-Za-z0-9.-]{0,79}"));
    const auto text = [](const std::string& value, int limit) {
        return !ii::core::trim_ascii(value).empty() && value.size() <= limit
            && !agent_text::Pattern("[\\x{0}-\\x{1f}\\x{7f}]").search(value).matched();
    };
    return id.search(identity.id).matched() && text(identity.name, 128) && text(identity.version, 64);
}
std::string serverName(const LocalApplicationIdentity& identity, const std::string& instance) {
    auto compact = instance;
    std::erase(compact, '-');
    return "app." + identity.id + '.' + compact;
}
std::string checkedDirectory(const std::string& directory) {
    if (directory.empty() || !iiFileProvider::fsio::path(directory).is_absolute() || directory.contains('\0'))
        throw Error(ErrorCode::InvalidArgument, "Local application registry requires an absolute directory");
    return iiFileProvider::fsio::text(iiFileProvider::fsio::path(directory).lexically_normal());
}
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
struct Descriptor {
    int value = -1;
    explicit Descriptor(int fd = -1) : value(fd) {}
    ~Descriptor() { if (value >= 0) ::close(value); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
};
bool privateStat(const struct stat& info, bool directory) {
    return info.st_uid == geteuid() && !(info.st_mode & 0077)
        && (directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode) && info.st_nlink == 1);
}
int openDirectory(const std::string& path, ErrorCode& error) {
    const int fd = iiFileProvider::native::openFile(std::string(path).data(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        error = errno == ENOENT ? ErrorCode::None : ErrorCode::StorageFailure;
        return -1;
    }
    struct stat info{};
    if (fstat(fd, &info) || !privateStat(info, true)) {
        ::close(fd); error = ErrorCode::Unauthorized; return -1;
    }
    return fd;
}
std::string readRecord(int directory, const std::string& name) {
    Descriptor file(iiFileProvider::native::openFileAt(directory, name.data(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (file.value < 0 || fstat(file.value, &info) || !privateStat(info, false)
        || info.st_size < 1 || info.st_size > recordLimit) return {};
    std::string bytes; bytes.resize(recordLimit + 1);
    std::ptrdiff_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = ::read(file.value, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return {};
        if (!count) break;
        offset += count;
    }
    if (offset > recordLimit) return {};
    bytes.resize(offset); return bytes;
}
#endif
}
std::string localApplicationsDirectory() {
    const auto environment=ii::process::current_environment().value_or(ii::process::Environment{});
    auto get=[&](const auto& key){return agent_text::lookup(environment,key);};
    if(auto path=get("IILOCALLLM_APP_ENDPOINTS"); !path.empty())return checkedDirectory(path);
#if defined(__APPLE__)
    auto base=get("HOME");
    if(!base.empty())base+="/Library/Application Support";
#elif defined(_WIN32)
    auto base=get("LOCALAPPDATA");
#else
    auto base=get("XDG_DATA_HOME");
    if(base.empty() && !get("HOME").empty())base=get("HOME")+"/.local/share";
#endif
    if(base.empty())throw Error(ErrorCode::InvalidArgument,"A local application registry directory is required");
    return iiFileProvider::fsio::PathInfo(checkedDirectory(base)).join("iisacc/AgentEndpoints");
}
LocalApplicationDiscovery discoverLocalApplications(const std::string& directory, int maxApplications) {
    const auto path = checkedDirectory(directory);
    if (maxApplications < 1 || maxApplications > 256)
        throw Error(ErrorCode::InvalidArgument, "Invalid local application discovery limit");
    LocalApplicationDiscovery result;
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
    Descriptor folder(openDirectory(path, result.error));
    if (folder.value < 0) return result;
    const int scan = dup(folder.value);
    DIR* stream = scan < 0 ? nullptr : fdopendir(scan);
    if (!stream) { if (scan >= 0) ::close(scan); result.error = ErrorCode::StorageFailure; return result; }
    std::vector<std::string> names; int visited = 0;
    while (const auto* entry = readdir(stream)) {
        const std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        if (++visited > scanLimit) { result.truncated = true; break; }
        if (name.ends_with(".json")) names.push_back(name);
    }
    closedir(stream); std::sort(names.begin(), names.end());
    for (const auto& name : names) {
        const auto bytes = readRecord(folder.value, name);
        
        const auto document = ii::json::read_document(bytes).value_or(ii::json::Item{});
        const auto object = document.object();
        LocalApplicationEndpoint endpoint;
        endpoint.application = {object["app_id"].text(), object["name"].text(), object["version"].text()};
        endpoint.instanceId = object["instance_id"].text();
        endpoint.endpoint = object["endpoint"].text();
        endpoint.bearerToken = object["bearer_token"].text();
        endpoint.processId = object["pid"].integer(-1);
        const auto url = ii::core::parse_uri(endpoint.endpoint);
        static const agent_text::Pattern credential(agent_text::anchor("[A-Za-z0-9_-]{43}"));
        if (!document.is_object() || object.size() != 8
            || object["schema"] != "iisacc.mcp-app/1" || !validIdentity(endpoint.application)
            || !ii::core::is_uuid(endpoint.instanceId) || ii::core::ascii_lower(endpoint.instanceId)!=endpoint.instanceId
            || name != endpoint.instanceId + ".json"
            || !url || url->scheme!="http" || url->host!="127.0.0.1"
            || !url->port || url->path!="/mcp"
            || url->query || url->fragment
            || !credential.search(object["bearer_token"].text()).matched()
            || endpoint.processId < 1 || endpoint.processId > std::numeric_limits<pid_t>::max()
            || object["pid"].number() != static_cast<double>(endpoint.processId)) {
            ++result.rejectedRecords; continue;
        }
        if (kill(static_cast<pid_t>(endpoint.processId), 0) != 0) { ++result.staleRecords; continue; }
        if (result.applications.size() >= maxApplications) { result.truncated = true; break; }
        endpoint.serverName = serverName(endpoint.application, endpoint.instanceId);
        result.applications.push_back(std::move(endpoint));
    }
#else
    (void)(path);
    result.error = ErrorCode::RuntimeUnavailable;
#endif
    return result;
}
class LocalApplicationServer::Impl {
public:
    LocalApplicationIdentity identity;
    ServerOptions server;
    LocalApplicationServerOptions options;
    std::unique_ptr<HttpServer> http;
    std::string instance, name, registration, error;
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
    std::unique_ptr<Descriptor> directory;
    ino_t recordInode = 0;
#endif
    Impl(LocalApplicationIdentity id, ServerOptions s, LocalApplicationServerOptions o)
        : identity(std::move(id)), server(std::move(s)), options(std::move(o)) {
        if (!validIdentity(identity) || options.http.authenticate)
            throw Error(ErrorCode::InvalidArgument, "Invalid local application identity or authentication override");
        options.directory = checkedDirectory(options.directory.empty() ? localApplicationsDirectory() : options.directory);
    }
    bool listen() {
        if (http) { error = "Local application server is already listening"; return false; }
        error.clear();
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
        const auto path = std::string(options.directory);
        if (!iiFileProvider::fsio::ensureDirectory(iiFileProvider::fsio::PathInfo(options.directory).parent())) {
            error = "Cannot create the local application registry parent"; return false;
        }
        if (::mkdir(path.data(), 0700) && errno != EEXIST) {
            error = "Cannot create the local application registry"; return false;
        }
        ErrorCode code = ErrorCode::None;
        directory = std::make_unique<Descriptor>(openDirectory(options.directory, code));
        if (directory->value < 0) { error = "Local application registry is not a private owned directory"; directory.reset(); return false; }
        instance = iiLocalLLM::detail::requestId();
        name = mcp::serverName(identity, instance);
        std::string random(32,0);
        if(RAND_bytes(reinterpret_cast<unsigned char*>(random.data()),32)!=1) {
            error="Cannot allocate an application credential"; directory.reset();return false;
        }
        const auto token=ii::core::encode_base64(random,true);
        const auto digest = ii::core::decode_hex(iiFileProvider::native::sha256(token)).value();
        auto httpOptions = options.http;
        httpOptions.authenticate = [digest, principal = identity.id](const std::string& value) {
            const auto supplied = ii::core::decode_hex(iiFileProvider::native::sha256(value)).value();
            unsigned char difference = 0;
            for (std::ptrdiff_t i = 0; i < digest.size(); ++i)
                difference |= static_cast<unsigned char>(digest[i]) ^ static_cast<unsigned char>(supplied[i]);
            return difference ? std::string() : principal;
        };
        auto serverOptions = server;
        serverOptions.implementation = {{"name", identity.name}, {"version", identity.version}};
        http = std::make_unique<HttpServer>([serverOptions](const std::string&) { return serverOptions; }, std::move(httpOptions));
        if (!http->listen()) { error = http->errorString(); http.reset(); directory.reset(); return false; }
        const auto object = ii::json::Object{{"schema", "iisacc.mcp-app/1"}, {"app_id", identity.id},
            {"name", identity.name}, {"version", identity.version}, {"instance_id", instance},
            {"pid", ::getpid()}, {"endpoint", http->endpoint()},
            {"bearer_token", std::string(token)}};
        const auto bytes = ii::json::serialize(object);
        const auto temporary = ('.' + instance + ".tmp");
        const auto published = (instance + ".json");
        Descriptor file(iiFileProvider::native::openFileAt(directory->value, temporary.data(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        bool ok = file.value >= 0; std::ptrdiff_t offset = 0;
        while (ok && offset < bytes.size()) {
            const auto count = ::write(file.value, bytes.data() + offset, bytes.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { ok = false; break; }
            offset += count;
        }
        struct stat info{};
        ok = ok && !fsync(file.value) && !fstat(file.value, &info)
            && !linkat(directory->value, temporary.data(), directory->value, published.data(), 0);
        if (file.value >= 0) unlinkat(directory->value, temporary.data(), 0);
        if (!ok) { error = "Cannot publish the local application endpoint"; close(); return false; }
        recordInode = info.st_ino;
        registration = iiFileProvider::fsio::PathInfo(options.directory).join(std::string(published));
        return true;
#else
        error = "Private local application discovery is not implemented on this platform";
        return false;
#endif
    }
    void close() {
#if (defined(__unix__) || defined(__APPLE__)) && !TARGET_OS_IPHONE && !defined(__ANDROID__)
        if (directory && !registration.empty()) {
            const auto file = (instance + ".json"); struct stat info{};
            if (!fstatat(directory->value, file.data(), &info, AT_SYMLINK_NOFOLLOW)
                && info.st_ino == recordInode) unlinkat(directory->value, file.data(), 0);
        }
        registration.clear(); directory.reset(); recordInode = 0;
#endif
        if (http) http->close();
        http.reset();
    }
};
LocalApplicationServer::LocalApplicationServer(LocalApplicationIdentity id, ServerOptions server, LocalApplicationServerOptions options)
    : d(std::make_unique<Impl>(std::move(id), std::move(server), std::move(options))) {}
LocalApplicationServer::~LocalApplicationServer() { d->close(); }
bool LocalApplicationServer::listen() { return d->listen(); }
std::string LocalApplicationServer::errorString() const { return d->error; }
std::string LocalApplicationServer::registrationPath() const { return d->registration; }
std::string LocalApplicationServer::serverName() const { return d->name; }
std::string LocalApplicationServer::endpoint() const { return d->http ? d->http->endpoint() : std::string{}; }
void LocalApplicationServer::close() { d->close(); }
}
