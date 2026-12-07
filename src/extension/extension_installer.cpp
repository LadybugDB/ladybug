#include "extension/extension_installer.h"

#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "common/exception/io.h"
#include "common/file_system/virtual_file_system.h"
#include "common/path_utils.h"
#include "httplib.h"
#include "main/client_context.h"
#include <format>

namespace lbug {
namespace extension {

namespace {

void applyProxyConfig(httplib::Client& client, const ExtensionRepoInfo& repoInfo) {
    auto proxyConfig = ExtensionUtils::getProxyConfigForURL(repoInfo.hostURL);
    if (!proxyConfig) {
        return;
    }
    client.set_proxy(proxyConfig->host, proxyConfig->port);
    if (!proxyConfig->username.empty()) {
        client.set_proxy_basic_auth(proxyConfig->username, proxyConfig->password);
    }
}

void configureSSLCerts(httplib::Client& client, const ExtensionRepoInfo& repoInfo) {
    // Only relevant for https - plain http/file clients have no SSL context.
    if (repoInfo.hostURL.rfind("https://", 0) != 0) {
        return;
    }
    if (auto caCertPath = ExtensionUtils::getCaCertPath()) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        client.set_ca_cert_path(caCertPath->caCertFilePath, caCertPath->caCertDirPath);
#endif
    }
}

httplib::Client createExtensionDownloadClient(const ExtensionRepoInfo& repoInfo) {
    httplib::Client client(repoInfo.hostURL.c_str());
    configureSSLCerts(client, repoInfo);
    applyProxyConfig(client, repoInfo);
    return client;
}

std::string makeTempExtensionPath(const std::string& localFilePath) {
    static std::atomic<uint64_t> tempCounter{0};
    std::hash<std::thread::id> threadHasher;
#ifdef _WIN32
    auto pid = _getpid();
#else
    auto pid = getpid();
#endif
    return localFilePath + ".tmp." + std::to_string(pid) + "." +
           std::to_string(threadHasher(std::this_thread::get_id())) + "." +
           std::to_string(tempCounter.fetch_add(1, std::memory_order_relaxed));
}

} // namespace

std::string ExtensionInstaller::getResolvedRepo() const {
    if (auto localPath = ExtensionUtils::resolveLocalRepoPath(info.repo,
            context.getClientConfig()->homeDirectory)) {
        return localPath->empty() ? info.repo : *localPath;
    }
    return info.repo;
}

void ExtensionInstaller::validateLocalSourceFile(const ExtensionRepoInfo& repoInfo) const {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto& sourcePath = repoInfo.hostPath;
    if (!sourcePath.empty() &&
        fs::is_regular_file(common::PathUtils::toNativePath(sourcePath), ec)) {
        return;
    }
    auto localRoot =
        ExtensionUtils::resolveLocalRepoPath(info.repo, context.getClientConfig()->homeDirectory);
    if (localRoot && !fs::exists(common::PathUtils::toNativePath(*localRoot), ec)) {
        throw common::IOException(std::format(
            "Failed to install extension: \"{}\" from local path '{}': path does not exist.",
            info.name, *localRoot));
    }
    if (localRoot && fs::is_directory(common::PathUtils::toNativePath(*localRoot), ec)) {
        auto expectedFile = common::PathUtils::toGenericUTF8String(
            common::PathUtils::toNativePath(sourcePath).filename());
        throw common::IOException(std::format(
            "Failed to install extension: \"{}\" from local directory '{}': could not find '{}' "
            "(extension version {}, platform {}).",
            info.name, *localRoot, expectedFile, LBUG_EXTENSION_VERSION, getPlatform()));
    }
    throw common::IOException(std::format(
        "Failed to install extension: \"{}\" from local path '{}': file does not exist or is "
        "not a regular file.",
        info.name, sourcePath.empty() ? info.repo : sourcePath));
}

void ExtensionInstaller::copyLocalExtensionFile(const ExtensionRepoInfo& repoInfo,
    const std::string& localFilePath) {
    validateLocalSourceFile(repoInfo);
    const auto& sourcePath = repoInfo.hostPath;
    std::ifstream in(common::PathUtils::toNativePath(sourcePath), std::ios::binary);
    if (!in.is_open()) {
        throw common::IOException(
            std::format("Failed to open local extension file '{}' for extension: \"{}\".",
                sourcePath, info.name));
    }

    // Write to a temp file, then atomically rename into place so that concurrent
    // readers (e.g. dlopen) never see a truncated or partially-written file.
    auto vfs = common::VirtualFileSystem::GetUnsafe(context);
    auto tempPath = makeTempExtensionPath(localFilePath);
    auto fileInfo = vfs->openFile(tempPath,
        common::FileOpenFlags(common::FileFlags::WRITE | common::FileFlags::READ_ONLY |
                              common::FileFlags::CREATE_AND_TRUNCATE_IF_EXISTS));
    try {
        std::array<uint8_t, 65536> buffer{};
        uint64_t offset = 0;
        while (in) {
            in.read(reinterpret_cast<char*>(buffer.data()),
                static_cast<std::streamsize>(buffer.size()));
            auto bytesRead = in.gcount();
            if (bytesRead > 0) {
                fileInfo->writeFile(buffer.data(), static_cast<uint64_t>(bytesRead), offset);
                offset += static_cast<uint64_t>(bytesRead);
            }
        }
        if (in.bad()) {
            throw common::IOException(
                std::format("Failed to read local extension file '{}' for extension: \"{}\".",
                    sourcePath, info.name));
        }
        fileInfo->syncFile();
    } catch (...) {
        fileInfo.reset();
        vfs->removeFileIfExists(tempPath, &context);
        throw;
    }
    fileInfo.reset();
    // Close the source stream before rename so self-copy (e.g. FORCE INSTALL from the managed
    // extension directory) does not fail with ERROR_SHARING_VIOLATION on Windows.
    in.close();
    try {
        vfs->renameFile(tempPath, localFilePath);
    } catch (...) {
        vfs->removeFileIfExists(tempPath, &context);
        throw;
    }
}

void ExtensionInstaller::tryDownloadExtensionFile(const ExtensionRepoInfo& repoInfo,
    const std::string& localFilePath) {
    if (ExtensionUtils::isLocalRepoInfo(repoInfo)) {
        copyLocalExtensionFile(repoInfo, localFilePath);
        return;
    }
    auto cli = createExtensionDownloadClient(repoInfo);
    httplib::Headers headers = {{"User-Agent", std::format("lbug/v{}", LBUG_EXTENSION_VERSION)}};
    auto res = cli.Get(repoInfo.hostPath.c_str(), headers);
    if (!res || res->status != 200) {
        if (res.error() == httplib::Error::Success) {
            // LCOV_EXCL_START
            throw common::IOException(
                std::format("HTTP Returns: {}, Failed to download extension: \"{}\" from {}.",
                    res.value().status, info.name, repoInfo.repoURL));
            // LCOC_EXCL_STOP
        } else {
            throw common::IOException(
                std::format("Failed to download extension: {} at URL {} (ERROR: {})", info.name,
                    repoInfo.repoURL, to_string(res.error())));
        }
    }

    // Download to a temp file, then atomically rename into place so that concurrent
    // readers (e.g. dlopen) never see a truncated or partially-written file.
    auto vfs = common::VirtualFileSystem::GetUnsafe(context);
    auto tempPath = makeTempExtensionPath(localFilePath);

    auto fileInfo = vfs->openFile(tempPath,
        common::FileOpenFlags(common::FileFlags::WRITE | common::FileFlags::READ_ONLY |
                              common::FileFlags::CREATE_AND_TRUNCATE_IF_EXISTS));
    try {
        fileInfo->writeFile(reinterpret_cast<const uint8_t*>(res->body.c_str()), res->body.size(),
            0 /* offset */);
        fileInfo->syncFile();
    } catch (...) {
        // Clean up the temp file on write failure before rethrowing.
        fileInfo.reset();
        vfs->removeFileIfExists(tempPath, &context);
        throw;
    }
    fileInfo.reset(); // Ensure the file handle is closed before rename.
    try {
        vfs->renameFile(tempPath, localFilePath);
    } catch (...) {
        // Clean up the temp file on rename failure (e.g. cross-filesystem edge case).
        vfs->removeFileIfExists(tempPath, &context);
        throw;
    }
}

bool ExtensionInstaller::install() {
    auto install = installExtension();
    if (install) {
        installDependencies();
    }
    return install;
}

bool ExtensionInstaller::installExtension() {
    if (info.repo.empty()) {
        throw common::IOException(std::format(
            "Failed to install extension: \"{}\": repository path cannot be empty.", info.name));
    }
    auto vfs = common::VirtualFileSystem::GetUnsafe(context);
    auto localLibFilePath =
        extension::ExtensionUtils::getLocalPathForExtensionLib(&context, info.name);
    if (vfs->fileOrPathExists(localLibFilePath) && !info.forceInstall) {
        // The extension has been installed, skip downloading from the repo.
        return false;
    }
    auto resolvedRepo = getResolvedRepo();
    auto libFileRepoInfo =
        extension::ExtensionUtils::getExtensionLibRepoInfo(info.name, resolvedRepo);
    if (ExtensionUtils::isLocalRepoInfo(libFileRepoInfo)) {
        validateLocalSourceFile(libFileRepoInfo);
    }
    auto localExtensionDir = context.getExtensionDir();
    if (!vfs->fileOrPathExists(localExtensionDir, &context)) {
        vfs->createDir(localExtensionDir);
    }
    auto localDirForExtension =
        extension::ExtensionUtils::getLocalDirForExtension(&context, info.name);
    if (!vfs->fileOrPathExists(localDirForExtension)) {
        vfs->createDir(localDirForExtension);
    }
    auto localDirForSharedLib = extension::ExtensionUtils::getLocalPathForSharedLib(&context);
    if (!vfs->fileOrPathExists(localDirForSharedLib)) {
        vfs->createDir(localDirForSharedLib);
    }
    // Re-check after creating dirs: another process may have installed it while we
    // were working.  Without this, both processes would download and rename, wasting
    // bandwidth (though atomic rename prevents data races in dlopen).
    if (vfs->fileOrPathExists(localLibFilePath) && !info.forceInstall) {
        return false;
    }

    tryDownloadExtensionFile(libFileRepoInfo, localLibFilePath);
    return true;
}

void ExtensionInstaller::installDependencies() {
    auto resolvedRepo = getResolvedRepo();
    auto extensionRepoInfo = ExtensionUtils::getExtensionInstallerRepoInfo(info.name, resolvedRepo);
    if (ExtensionUtils::isLocalRepoInfo(extensionRepoInfo)) {
        std::error_code ec;
        if (extensionRepoInfo.hostPath.empty() ||
            !std::filesystem::is_regular_file(
                common::PathUtils::toNativePath(extensionRepoInfo.hostPath), ec)) {
            // The extension doesn't have an installer in the local source.
            return;
        }
        auto extensionInstallerPath =
            ExtensionUtils::getLocalPathForExtensionInstaller(&context, info.name);
        tryDownloadExtensionFile(extensionRepoInfo, extensionInstallerPath);
        auto libLoader = ExtensionLibLoader(info.name, extensionInstallerPath.c_str());
        auto install = libLoader.getInstallFunc();
        (*install)(resolvedRepo, context);
        return;
    }
    auto cli = createExtensionDownloadClient(extensionRepoInfo);
    httplib::Headers headers = {{"User-Agent", std::format("lbug/v{}", LBUG_EXTENSION_VERSION)}};
    auto res = cli.Get(extensionRepoInfo.hostPath.c_str(), headers);
    if (!res || res->status != 200) {
        // The extension doesn't have an installer.
        return;
    }
    auto extensionInstallerPath =
        ExtensionUtils::getLocalPathForExtensionInstaller(&context, info.name);
    tryDownloadExtensionFile(extensionRepoInfo, extensionInstallerPath);
    auto libLoader = ExtensionLibLoader(info.name, extensionInstallerPath.c_str());
    auto install = libLoader.getInstallFunc();
    (*install)(info.repo, context);
}

} // namespace extension
} // namespace lbug
