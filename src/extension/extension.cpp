#include "extension/extension.h"

#include <array>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <string_view>

#include "common/exception/io.h"
#include "common/path_utils.h"
#include "common/string_utils.h"
#include "common/system_message.h"
#include "main/client_context.h"
#include "main/database.h"
#include "storage/storage_manager.h"
#ifdef _WIN32

#include "windows.h"
#define RTLD_NOW 0
#define RTLD_LOCAL 0

#else
#include <dlfcn.h>

#include <format>
#endif

namespace lbug {
namespace extension {

namespace {

struct ParsedURL {
    std::string scheme;
    std::string host;
    int port = -1;
};

std::string getEnv(const char* name) {
    const auto value = std::getenv(name); // NOLINT(*-mt-unsafe)
    return value == nullptr ? "" : value;
}

std::string getProxyEnv(std::initializer_list<const char*> names) {
    for (auto name : names) {
        auto value = getEnv(name);
        if (!value.empty()) {
            return value;
        }
    }
    return "";
}

int parsePort(const std::string& port) {
    try {
        auto parsedPort = std::stoi(port);
        return parsedPort > 0 && parsedPort <= 65535 ? parsedPort : -1;
    } catch (...) {
        return -1;
    }
}

ParsedURL parseURL(std::string url) {
    ParsedURL result;
    auto schemeEnd = url.find("://");
    if (schemeEnd != std::string::npos) {
        result.scheme = common::StringUtils::getLower(url.substr(0, schemeEnd));
        url = url.substr(schemeEnd + 3);
    }
    auto pathStart = url.find_first_of("/?#");
    if (pathStart != std::string::npos) {
        url = url.substr(0, pathStart);
    }
    auto atPos = url.rfind('@');
    if (atPos != std::string::npos) {
        url = url.substr(atPos + 1);
    }
    if (url.starts_with('[')) {
        auto bracketEnd = url.find(']');
        if (bracketEnd != std::string::npos) {
            result.host = url.substr(1, bracketEnd - 1);
            if (bracketEnd + 1 < url.size() && url[bracketEnd + 1] == ':') {
                result.port = parsePort(url.substr(bracketEnd + 2));
            }
        }
        return result;
    }
    auto portPos = url.rfind(':');
    if (portPos != std::string::npos && url.find(':') == portPos) {
        result.host = url.substr(0, portPos);
        result.port = parsePort(url.substr(portPos + 1));
    } else {
        result.host = url;
    }
    return result;
}

bool noProxyMatches(std::string noProxy, const ParsedURL& target) {
    auto targetHost = common::StringUtils::getLower(target.host);
    while (!noProxy.empty()) {
        auto commaPos = noProxy.find(',');
        auto entry = commaPos == std::string::npos ? noProxy : noProxy.substr(0, commaPos);
        entry = common::StringUtils::ltrim(common::StringUtils::rtrim(entry));
        entry = common::StringUtils::getLower(entry);
        if (entry == "*") {
            return true;
        }
        if (entry.starts_with('.')) {
            if (targetHost.ends_with(entry)) {
                return true;
            }
        } else {
            auto entryHost = parseURL(entry).host;
            entryHost = common::StringUtils::getLower(entryHost);
            if (targetHost == entryHost || targetHost.ends_with("." + entryHost)) {
                return true;
            }
        }
        if (commaPos == std::string::npos) {
            break;
        }
        noProxy = noProxy.substr(commaPos + 1);
    }
    return false;
}

bool isWindowsDrivePath(std::string_view path) {
    return path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) &&
           path[1] == ':' && (path[2] == '/' || path[2] == '\\');
}

int hexDigitValue(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

std::string decodePercentEncoding(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\0') {
            throw common::IOException("Invalid file:// URI: embedded NUL byte is not allowed.");
        }
        if (input[i] == '%' && i + 2 < input.size()) {
            auto hi = hexDigitValue(input[i + 1]);
            auto lo = hexDigitValue(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                auto decoded = static_cast<char>((hi << 4) | lo);
                if (decoded == '\0') {
                    throw common::IOException(
                        "Invalid file:// URI: percent-encoded NUL byte (%00) is not allowed.");
                }
                out.push_back(decoded);
                i += 2;
                continue;
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

std::string ensureTrailingSlash(const std::string& repo) {
    if (!repo.empty() && repo.back() != '/') {
        return repo + '/';
    }
    return repo;
}

ExtensionRepoInfo makeLocalRepoInfo(const std::string& localPath) {
    return {localPath, ExtensionUtils::LOCAL_FILE_URL_SCHEME,
        localPath.empty() ? "" : std::string{ExtensionUtils::LOCAL_FILE_URL_SCHEME} + localPath};
}

std::filesystem::path selectFirstExistingLocalFile(
    std::initializer_list<std::filesystem::path> candidates) {
    std::error_code ec;
    for (const auto& candidate : candidates) {
        if (std::filesystem::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }
    return *candidates.begin();
}

} // namespace

std::string getOS() {
    std::string os = "linux";
#if !defined(_GLIBCXX_USE_CXX11_ABI) || _GLIBCXX_USE_CXX11_ABI == 0
    if (os == "linux") {
        os = "linux_old";
    }
#endif
#ifdef _WIN32
    os = "win";
#elif defined(__APPLE__)
    os = "osx";
#endif
    return os;
}

std::string getArch() {
    std::string arch = "amd64";
#if defined(__i386__) || defined(_M_IX86)
    arch = "x86";
#elif defined(__aarch64__) || defined(__ARM_ARCH_ISA_A64)
    arch = "arm64";
#endif
    return arch;
}

std::string getPlatform() {
    return getOS() + "_" + getArch();
}

static ExtensionRepoInfo getExtensionRepoInfo(const std::string& extensionURL) {
    auto parsedURL = parseURL(extensionURL);
    auto scheme = parsedURL.scheme.empty() ? "http" : parsedURL.scheme;
    auto hostStart = extensionURL.find("://");
    hostStart = hostStart == std::string::npos ? 0 : hostStart + 3;
    auto hostPathStart = extensionURL.find('/', hostStart);
    auto hostName = hostPathStart == std::string::npos ?
                        extensionURL.substr(hostStart) :
                        extensionURL.substr(hostStart, hostPathStart - hostStart);
    auto hostURL = std::format("{}://{}", scheme, hostName);
    auto hostPath = hostPathStart == std::string::npos ? "/" : extensionURL.substr(hostPathStart);
    return {hostPath, hostURL, extensionURL};
}

std::string ExtensionSourceUtils::toString(ExtensionSource source) {
    switch (source) {
    case ExtensionSource::OFFICIAL:
        return "OFFICIAL";
    case ExtensionSource::USER:
        return "USER";
    case ExtensionSource::STATIC_LINKED:
        return "STATIC LINK";
    default:
        UNREACHABLE_CODE;
    }
}

static ExtensionRepoInfo getExtensionFilePath(const std::string& extensionName,
    const std::string& extensionRepo, const std::string& fileName) {
    auto extensionURL =
        std::format(ExtensionUtils::EXTENSION_FILE_REPO_PATH, ensureTrailingSlash(extensionRepo),
            LBUG_EXTENSION_VERSION, getPlatform(), extensionName, fileName);
    return getExtensionRepoInfo(extensionURL);
}

static ExtensionRepoInfo getLocalAuxExtensionRepoInfo(const std::string& extensionName,
    const std::string& localRepoPath, const std::string& fileName) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path basePath = common::PathUtils::toNativePath(localRepoPath);
    if (!fs::is_directory(basePath, ec)) {
        return makeLocalRepoInfo("");
    }
    auto extLower = common::StringUtils::getLower(extensionName);
    auto version = std::string{LBUG_EXTENSION_VERSION};
    auto platform = getPlatform();
    auto resolved = selectFirstExistingLocalFile({
        basePath / ("v" + version) / platform / extLower / fileName,
        basePath / version / platform / extLower / fileName,
        basePath / extLower / fileName,
        basePath / fileName,
    });
    return makeLocalRepoInfo(common::PathUtils::toGenericUTF8String(resolved));
}

std::optional<std::string> ExtensionUtils::resolveLocalRepoPath(const std::string& extensionRepo,
    const std::string& homeDirectory) {
    if (extensionRepo.empty()) {
        return std::nullopt;
    }
    auto schemeEnd = extensionRepo.find("://");
    if (schemeEnd != std::string::npos) {
        auto scheme = common::StringUtils::getLower(extensionRepo.substr(0, schemeEnd));
        if (scheme != "file") {
            return std::nullopt;
        }
        auto afterScheme = std::string_view{extensionRepo}.substr(schemeEnd + 3);
        if (afterScheme.empty()) {
            return std::string{};
        }
        std::string_view pathPart;
        if (afterScheme.front() == '/') {
            pathPart = afterScheme;
        } else {
            auto slashPos = afterScheme.find('/');
            auto authority =
                common::StringUtils::getLower(std::string{afterScheme.substr(0, slashPos)});
            if (authority != "localhost" || slashPos == std::string_view::npos) {
                throw common::IOException(std::format(
                    "Invalid file:// URI '{}': only empty or 'localhost' authority with an "
                    "absolute path is supported.",
                    extensionRepo));
            }
            pathPart = afterScheme.substr(slashPos);
        }
        auto rest = decodePercentEncoding(pathPart);
        if (rest.size() >= 4 && rest[0] == '/' &&
            isWindowsDrivePath(std::string_view{rest}.substr(1))) {
            rest = rest.substr(1);
        }
        return rest;
    }
    if (extensionRepo == "~" || extensionRepo.starts_with("~/") ||
        extensionRepo.starts_with("~\\")) {
        auto home = homeDirectory.empty() ? main::ClientContext::getUserHomeDir() : homeDirectory;
        if (!home.empty()) {
            while (home.size() > 1 && (home.back() == '/' || home.back() == '\\')) {
                home.pop_back();
            }
            // Preserve local-path classification on subsequent resolution passes when
            // home_directory is set to a bare relative path (e.g. "my_home").
            if (!home.starts_with('/') && !home.starts_with('\\') && home != "." && home != ".." &&
                !home.starts_with("./") && !home.starts_with(".\\") && !home.starts_with("../") &&
                !home.starts_with("..\\") && !isWindowsDrivePath(home)) {
                home = "./" + home;
            }
            auto suffix = extensionRepo.substr(1);
            if ((home.back() == '/' || home.back() == '\\') && !suffix.empty() &&
                (suffix.front() == '/' || suffix.front() == '\\')) {
                suffix = suffix.substr(1);
            }
            return home + suffix;
        }
        return extensionRepo;
    }
    if (extensionRepo.starts_with('/') || extensionRepo.starts_with('\\') || extensionRepo == "." ||
        extensionRepo == ".." || extensionRepo.starts_with("./") ||
        extensionRepo.starts_with(".\\") || extensionRepo.starts_with("../") ||
        extensionRepo.starts_with("..\\") || isWindowsDrivePath(extensionRepo)) {
        return extensionRepo;
    }
    std::error_code ec;
    if (std::filesystem::exists(common::PathUtils::toNativePath(extensionRepo), ec)) {
        return extensionRepo;
    }
    return std::nullopt;
}

bool ExtensionUtils::isLocalRepoInfo(const ExtensionRepoInfo& repoInfo) {
    return repoInfo.hostURL == LOCAL_FILE_URL_SCHEME;
}

ExtensionRepoInfo ExtensionUtils::getExtensionLibRepoInfo(const std::string& extensionName,
    const std::string& extensionRepo) {
    if (auto localRepoPath = resolveLocalRepoPath(extensionRepo)) {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path basePath = common::PathUtils::toNativePath(*localRepoPath);
        if (fs::is_regular_file(basePath, ec)) {
            return makeLocalRepoInfo(common::PathUtils::toGenericUTF8String(basePath));
        }
        if (fs::is_directory(basePath, ec)) {
            auto extLower = common::StringUtils::getLower(extensionName);
            auto fileName = getExtensionFileName(extensionName);
            auto flatFileName = std::format("{}.{}", extLower, EXTENSION_FILE_SUFFIX);
            auto version = std::string{LBUG_EXTENSION_VERSION};
            auto platform = getPlatform();
            auto resolved = selectFirstExistingLocalFile({
                basePath / ("v" + version) / platform / extLower / fileName,
                basePath / version / platform / extLower / fileName,
                basePath / extLower / fileName,
                basePath / fileName,
                basePath / flatFileName,
            });
            return makeLocalRepoInfo(common::PathUtils::toGenericUTF8String(resolved));
        }
        return makeLocalRepoInfo(common::PathUtils::toGenericUTF8String(basePath));
    }
    return getExtensionFilePath(extensionName, extensionRepo, getExtensionFileName(extensionName));
}

ExtensionRepoInfo ExtensionUtils::getExtensionLoaderRepoInfo(const std::string& extensionName,
    const std::string& extensionRepo) {
    auto fileName = getExtensionFileName(extensionName + EXTENSION_LOADER_SUFFIX);
    if (auto localRepoPath = resolveLocalRepoPath(extensionRepo)) {
        return getLocalAuxExtensionRepoInfo(extensionName, *localRepoPath, fileName);
    }
    return getExtensionFilePath(extensionName, extensionRepo, fileName);
}

ExtensionRepoInfo ExtensionUtils::getExtensionInstallerRepoInfo(const std::string& extensionName,
    const std::string& extensionRepo) {
    auto fileName = getExtensionFileName(extensionName + EXTENSION_INSTALLER_SUFFIX);
    if (auto localRepoPath = resolveLocalRepoPath(extensionRepo)) {
        return getLocalAuxExtensionRepoInfo(extensionName, *localRepoPath, fileName);
    }
    return getExtensionFilePath(extensionName, extensionRepo, fileName);
}

ExtensionRepoInfo ExtensionUtils::getSharedLibRepoInfo(const std::string& fileName,
    const std::string& extensionRepo) {
    if (auto localRepoPath = resolveLocalRepoPath(extensionRepo)) {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path basePath = common::PathUtils::toNativePath(*localRepoPath);
        if (fs::is_directory(basePath, ec)) {
            auto version = std::string{LBUG_EXTENSION_VERSION};
            auto platform = getPlatform();
            auto resolved = selectFirstExistingLocalFile({
                basePath / ("v" + version) / platform / "common" / fileName,
                basePath / version / platform / "common" / fileName,
                basePath / "common" / fileName,
                basePath / fileName,
            });
            return makeLocalRepoInfo(common::PathUtils::toGenericUTF8String(resolved));
        }
        return makeLocalRepoInfo(
            common::PathUtils::toGenericUTF8String(basePath / "common" / fileName));
    }
    auto extensionURL = std::format(SHARED_LIB_REPO, ensureTrailingSlash(extensionRepo),
        LBUG_EXTENSION_VERSION, getPlatform(), fileName);
    return getExtensionRepoInfo(extensionURL);
}

std::optional<ExtensionProxyConfig> ExtensionUtils::parseProxyConfig(const std::string& proxyURL) {
    auto parsedURL = parseURL(proxyURL);
    if (parsedURL.host.empty()) {
        return std::nullopt;
    }
    ExtensionProxyConfig config{parsedURL.host, parsedURL.port == -1 ? 80 : parsedURL.port, "", ""};
    auto authority = proxyURL;
    auto schemeEnd = authority.find("://");
    if (schemeEnd != std::string::npos) {
        authority = authority.substr(schemeEnd + 3);
    }
    auto pathStart = authority.find_first_of("/?#");
    if (pathStart != std::string::npos) {
        authority = authority.substr(0, pathStart);
    }
    auto atPos = authority.rfind('@');
    if (atPos != std::string::npos) {
        auto userInfo = authority.substr(0, atPos);
        auto passwordPos = userInfo.find(':');
        if (passwordPos == std::string::npos) {
            config.username = userInfo;
        } else {
            config.username = userInfo.substr(0, passwordPos);
            config.password = userInfo.substr(passwordPos + 1);
        }
    }
    return config;
}

std::optional<ExtensionProxyConfig> ExtensionUtils::getProxyConfigForURL(const std::string& url) {
    auto targetURL = parseURL(url);
    if (targetURL.host.empty()) {
        return std::nullopt;
    }
    auto noProxy = getProxyEnv({"LADYBUG_NO_PROXY", "no_proxy", "NO_PROXY"});
    if (!noProxy.empty() && noProxyMatches(noProxy, targetURL)) {
        return std::nullopt;
    }
    std::string proxyURL;
    if (targetURL.scheme == "https") {
        proxyURL = getProxyEnv({"LADYBUG_HTTPS_PROXY", "https_proxy", "HTTPS_PROXY"});
    } else {
        proxyURL = getProxyEnv({"LADYBUG_HTTP_PROXY", "http_proxy", "HTTP_PROXY"});
    }
    if (proxyURL.empty()) {
        proxyURL = getProxyEnv({"LADYBUG_ALL_PROXY", "all_proxy", "ALL_PROXY"});
    }
    return proxyURL.empty() ? std::nullopt : parseProxyConfig(proxyURL);
}

std::optional<ExtensionCaCertPath> ExtensionUtils::getCaCertPath() {
    namespace fs = std::filesystem;
    std::error_code ec;

    // 1. Respect SSL_CERT_FILE environment variable (OpenSSL standard).
    if (const char* env = std::getenv("SSL_CERT_FILE")) { // NOLINT(*-mt-unsafe)
        if (fs::exists(env, ec) && !fs::is_empty(env, ec)) {
            return ExtensionCaCertPath{env, ""};
        }
    }
    // 2. Respect SSL_CERT_DIR environment variable (OpenSSL standard).
    if (const char* env = std::getenv("SSL_CERT_DIR")) { // NOLINT(*-mt-unsafe)
        if (fs::is_directory(env, ec)) {
            return ExtensionCaCertPath{"", env};
        }
    }
    // 3. Probe well-known CA bundle file locations by distro.
    constexpr std::array<const char*, 6> wellKnownFiles = {
        "/etc/ssl/certs/ca-certificates.crt", // Debian / Ubuntu
        "/etc/pki/tls/certs/ca-bundle.crt",   // RHEL / Fedora / CentOS
        "/etc/ssl/ca-bundle.pem",             // openSUSE
        "/etc/ssl/certs/ca-bundle.crt",       // Alpine / Arch (alt)
        "/etc/pki/tls/cert.pem",              // RHEL / Fedora (alternate)
        "/etc/ssl/cert.pem",                  // macOS (Homebrew openssl), some BSDs
    };
    for (const auto* path : wellKnownFiles) {
        if (fs::exists(path, ec) && !fs::is_empty(path, ec)) {
            return ExtensionCaCertPath{path, ""};
        }
    }
    // 4. Probe well-known CApath directories (Debian hashed-symlink layout).
    constexpr std::array<const char*, 2> wellKnownDirs = {
        "/etc/ssl/certs",     // Debian / Ubuntu (hashed symlinks)
        "/etc/pki/tls/certs", // RHEL (fallback, mixed)
    };
    for (const auto* path : wellKnownDirs) {
        if (fs::is_directory(path, ec)) {
            return ExtensionCaCertPath{"", path};
        }
    }
    // No CA bundle found - let OpenSSL fall back to its compile-time defaults
    // (SSL_CTX_set_default_verify_paths on Linux; Windows cert store on Windows).
    return std::nullopt;
}

std::string ExtensionUtils::getExtensionFileName(const std::string& name) {
    return std::format(EXTENSION_FILE_NAME, common::StringUtils::getLower(name),
        EXTENSION_FILE_SUFFIX);
}

std::string ExtensionUtils::getLocalPathForExtensionLib(main::ClientContext* context,
    const std::string& extensionName) {
    return std::format("{}/{}", getLocalDirForExtension(context, extensionName),
        getExtensionFileName(extensionName));
}

std::string ExtensionUtils::getLocalPathForExtensionLoader(main::ClientContext* context,
    const std::string& extensionName) {
    return std::format("{}/{}", getLocalDirForExtension(context, extensionName),
        getExtensionFileName(extensionName + EXTENSION_LOADER_SUFFIX));
}

std::string ExtensionUtils::getLocalPathForExtensionInstaller(main::ClientContext* context,
    const std::string& extensionName) {
    return std::format("{}/{}", getLocalDirForExtension(context, extensionName),
        getExtensionFileName(extensionName + EXTENSION_INSTALLER_SUFFIX));
}

std::string ExtensionUtils::getLocalDirForExtension(main::ClientContext* context,
    const std::string& extensionName) {
    return std::format("{}{}", context->getExtensionDir(), extensionName);
}

std::string ExtensionUtils::appendLibSuffix(const std::string& libName) {
    auto os = getOS();
    std::string suffix;
    if (os == "linux" || os == "linux_old") {
        suffix = "so";
    } else if (os == "osx") {
        suffix = "dylib";
    } else {
        UNREACHABLE_CODE;
    }
    return std::format("{}.{}", libName, suffix);
}

std::string ExtensionUtils::getLocalPathForSharedLib(main::ClientContext* context,
    const std::string& libName) {
    return std::format("{}common/{}", context->getExtensionDir(), libName);
}

std::string ExtensionUtils::getLocalPathForSharedLib(main::ClientContext* context) {
    return std::format("{}common/", context->getExtensionDir());
}

bool ExtensionUtils::isOfficialExtension(const std::string& extension) {
    auto extensionUpperCase = common::StringUtils::getUpper(extension);
    for (auto& officialExtension : OFFICIAL_EXTENSION) {
        if (officialExtension == extensionUpperCase) {
            return true;
        }
    }
    return false;
}

void ExtensionUtils::registerIndexType(main::Database& database, storage::IndexType type) {
    database.getStorageManager()->registerIndexType(std::move(type));
}

#ifdef _WIN32
// Windows reports a dependency it cannot find as ERROR_MOD_NOT_FOUND against the library we asked
// for, so the message names the extension while the file actually missing is something the
// extension links against. Say so, rather than leaving users to guess which module is meant.
static std::string dlMissingDependencyHint(const std::string& path) {
    // Capture the code before touching the filesystem, which would overwrite it -- the caller still
    // needs GetLastError() intact for dlErrMessage().
    const auto errorCode = GetLastError();
    const auto extensionExists = std::filesystem::exists(path);
    SetLastError(errorCode);
    if (errorCode != ERROR_MOD_NOT_FOUND || !extensionExists) {
        return "";
    }
    return "\nThe extension itself was found, so a library it depends on is the one that could not "
           "be located. Extensions link against OpenSSL 3 (libssl-3-x64.dll and "
           "libcrypto-3-x64.dll), which is not distributed with them.";
}
#else
static std::string dlMissingDependencyHint(const std::string&) {
    return "";
}
#endif

ExtensionLibLoader::ExtensionLibLoader(const std::string& extensionName, const std::string& path)
    : extensionName{extensionName} {
    libHdl = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (libHdl == nullptr) {
        // Read before dlErrMessage(), which is also driven by GetLastError().
        const auto hint = dlMissingDependencyHint(path);
        throw common::IOException(std::format(
            "Failed to load library: {} which is needed by extension: {}.\nError: {}.{}", path,
            extensionName, common::dlErrMessage(), hint));
    }
}

ext_load_func_t ExtensionLibLoader::getLoadFunc() {
    return (ext_load_func_t)getDynamicLibFunc(EXTENSION_LOAD_FUNC_NAME);
}

ext_init_func_t ExtensionLibLoader::getInitFunc() {
    return (ext_init_func_t)getDynamicLibFunc(EXTENSION_INIT_FUNC_NAME);
}

ext_name_func_t ExtensionLibLoader::getNameFunc() {
    return (ext_name_func_t)getDynamicLibFunc(EXTENSION_NAME_FUNC_NAME);
}

ext_install_func_t ExtensionLibLoader::getInstallFunc() {
    return (ext_install_func_t)getDynamicLibFunc(EXTENSION_INSTALL_FUNC_NAME);
}

void ExtensionLibLoader::unload() {
    DASSERT(libHdl != nullptr);
    dlclose(libHdl);
    libHdl = nullptr;
}

void* ExtensionLibLoader::getDynamicLibFunc(const std::string& funcName) {
    DASSERT(libHdl != nullptr);
    auto sym = dlsym(libHdl, funcName.c_str());
    if (sym == nullptr) {
        throw common::IOException(
            std::format("Failed to load {} function in extension {}.\nError: {}", funcName,
                extensionName, common::dlErrMessage()));
    }
    return sym;
}

#ifdef _WIN32
std::wstring utf8ToUnicode(const char* input) {
    uint32_t result;

    result = MultiByteToWideChar(CP_UTF8, 0, input, -1, nullptr, 0);
    if (result == 0) {
        throw common::IOException("Failure in MultiByteToWideChar");
    }
    auto buffer = std::make_unique<wchar_t[]>(result);
    result = MultiByteToWideChar(CP_UTF8, 0, input, -1, buffer.get(), result);
    if (result == 0) {
        throw common::IOException("Failure in MultiByteToWideChar");
    }
    return std::wstring(buffer.get(), result);
}

void* dlopen(const char* file, int /*mode*/) {
    DASSERT(file);
    auto fpath = utf8ToUnicode(file);
    return (void*)LoadLibraryW(fpath.c_str());
}

void* dlsym(void* handle, const char* name) {
    DASSERT(handle);
    return (void*)GetProcAddress((HINSTANCE)handle, name);
}

void dlclose(void* handle) {
    DASSERT(handle);
    FreeLibrary((HINSTANCE)handle);
}
#endif

} // namespace extension
} // namespace lbug
