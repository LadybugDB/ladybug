#include <filesystem>
#include <fstream>
#include <string>

#include "common/exception/io.h"
#include "extension/extension.h"
#include "gtest/gtest.h"

namespace fs = std::filesystem;
using namespace lbug::extension;

namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& suffix) {
        auto base = fs::temp_directory_path() / ("lbug_ext_local_test_" + suffix);
        fs::remove_all(base);
        fs::create_directories(base);
        dir = base;
    }

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    const fs::path& path() const { return dir; }

private:
    fs::path dir;
};

void writeFile(const fs::path& filePath, const std::string& content) {
    fs::create_directories(filePath.parent_path());
    std::ofstream out(filePath, std::ios::binary);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

} // namespace

TEST(ExtensionLocalInstallUtilsTest, ClassifiesRemoteAndLocalRepoPaths) {
    EXPECT_FALSE(
        ExtensionUtils::resolveLocalRepoPath("https://extension.ladybugdb.com/").has_value());
    EXPECT_FALSE(
        ExtensionUtils::resolveLocalRepoPath("http://localhost/extension/repo/").has_value());
    EXPECT_FALSE(ExtensionUtils::resolveLocalRepoPath("ftp://example.com/repo").has_value());
    EXPECT_FALSE(ExtensionUtils::resolveLocalRepoPath("").has_value());

    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("/opt/ladybug/repo"), "/opt/ladybug/repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("./local_repo"), "./local_repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("../local_repo"), "../local_repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("C:\\ladybug\\repo"), "C:\\ladybug\\repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("C:/ladybug/repo"), "C:/ladybug/repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("~/ext/repo", "/tmp/home"),
        "/tmp/home/ext/repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("~/ext/repo", "/tmp/home/"),
        "/tmp/home/ext/repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("~/ext/repo", "/"), "/ext/repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("~", "/"), "/");

    // Bare relative home_directory preserves local classification on subsequent passes.
    auto relHomeResolved =
        ExtensionUtils::resolveLocalRepoPath("~/ext/repo", "nonexistent_rel_home");
    ASSERT_TRUE(relHomeResolved.has_value());
    EXPECT_EQ(*relHomeResolved, "./nonexistent_rel_home/ext/repo");
    auto relHomeRepoInfo = ExtensionUtils::getExtensionLibRepoInfo("fts", *relHomeResolved);
    EXPECT_TRUE(ExtensionUtils::isLocalRepoInfo(relHomeRepoInfo));
}

TEST(ExtensionLocalInstallUtilsTest, ResolvesFileURIs) {
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("file:///opt/ladybug/repo"),
        "/opt/ladybug/repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("FILE:///opt/ladybug/repo"),
        "/opt/ladybug/repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("file://localhost/opt/ladybug/repo"),
        "/opt/ladybug/repo");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("file:///opt/my%20repo/libfts.lbug_extension"),
        "/opt/my repo/libfts.lbug_extension");
    EXPECT_EQ(ExtensionUtils::resolveLocalRepoPath("file:///C:/ladybug/repo"), "C:/ladybug/repo");
    auto emptyFileURI = ExtensionUtils::resolveLocalRepoPath("file://");
    ASSERT_TRUE(emptyFileURI.has_value());
    EXPECT_TRUE(emptyFileURI->empty());

    // Reject non-localhost authorities and percent-encoded NUL bytes.
    EXPECT_THROW(ExtensionUtils::resolveLocalRepoPath("file://somehost/opt/ladybug/repo"),
        lbug::common::IOException);
    EXPECT_THROW(ExtensionUtils::resolveLocalRepoPath("file://nonexistent/libfts.lbug_extension"),
        lbug::common::IOException);
    EXPECT_THROW(ExtensionUtils::resolveLocalRepoPath("file://localhost"),
        lbug::common::IOException);
    EXPECT_THROW(
        ExtensionUtils::resolveLocalRepoPath("file:///opt/bad%00path/libfts.lbug_extension"),
        lbug::common::IOException);
}

TEST(ExtensionLocalInstallUtilsTest, NormalizesHTTPWithoutTrailingSlash) {
    auto repoInfo =
        ExtensionUtils::getExtensionLibRepoInfo("json", "https://extension.ladybugdb.com");
    EXPECT_FALSE(ExtensionUtils::isLocalRepoInfo(repoInfo));
    EXPECT_EQ(repoInfo.hostURL, "https://extension.ladybugdb.com");
    EXPECT_EQ(repoInfo.hostPath, "/v" + std::string{LBUG_EXTENSION_VERSION} + "/" + getPlatform() +
                                     "/json/libjson.lbug_extension");
}

TEST(ExtensionLocalInstallUtilsTest, ResolvesDirectLocalFile) {
    ScopedTempDir tmp("direct_file");
    auto filePath = tmp.path() / "fts.lbug_extension";
    writeFile(filePath, "fake-ext-binary");

    auto repoInfo = ExtensionUtils::getExtensionLibRepoInfo("fts", filePath.string());
    EXPECT_TRUE(ExtensionUtils::isLocalRepoInfo(repoInfo));
    EXPECT_EQ(fs::path(repoInfo.hostPath), filePath);

    auto installerInfo = ExtensionUtils::getExtensionInstallerRepoInfo("fts", filePath.string());
    EXPECT_TRUE(ExtensionUtils::isLocalRepoInfo(installerInfo));
    EXPECT_TRUE(installerInfo.hostPath.empty());
}

TEST(ExtensionLocalInstallUtilsTest, ResolvesDirectoryLayoutsInPriorityOrder) {
    ScopedTempDir tmp("dir_layouts");
    const std::string version = LBUG_EXTENSION_VERSION;
    const std::string platform = getPlatform();

    auto flatPath = tmp.path() / "fts.lbug_extension";
    auto libFlatPath = tmp.path() / "libfts.lbug_extension";
    auto platformDirPath = tmp.path() / "fts" / "libfts.lbug_extension";
    auto packagerPath = tmp.path() / version / platform / "fts" / "libfts.lbug_extension";
    auto mirrorPath = tmp.path() / ("v" + version) / platform / "fts" / "libfts.lbug_extension";

    // Flat without lib prefix (issue #1787 layout)
    writeFile(flatPath, "flat");
    EXPECT_EQ(
        fs::path(ExtensionUtils::getExtensionLibRepoInfo("fts", tmp.path().string()).hostPath),
        flatPath);

    // Flat with lib prefix takes precedence over flat without lib prefix
    writeFile(libFlatPath, "lib-flat");
    EXPECT_EQ(
        fs::path(ExtensionUtils::getExtensionLibRepoInfo("fts", tmp.path().string()).hostPath),
        libFlatPath);

    // Platform dir (<name>/lib<name>.lbug_extension) takes precedence
    writeFile(platformDirPath, "platform-dir");
    EXPECT_EQ(
        fs::path(ExtensionUtils::getExtensionLibRepoInfo("fts", tmp.path().string()).hostPath),
        platformDirPath);

    // Packager layout (<version>/<platform>/<name>/lib<name>.lbug_extension, issue #1000)
    writeFile(packagerPath, "packager");
    EXPECT_EQ(
        fs::path(ExtensionUtils::getExtensionLibRepoInfo("fts", tmp.path().string()).hostPath),
        packagerPath);

    // Mirror layout (v<version>/<platform>/<name>/lib<name>.lbug_extension) has highest priority
    writeFile(mirrorPath, "mirror");
    EXPECT_EQ(
        fs::path(ExtensionUtils::getExtensionLibRepoInfo("fts", tmp.path().string()).hostPath),
        mirrorPath);
}

TEST(ExtensionLocalInstallUtilsTest, ResolvesSharedLibAndLoaderFromLocalRepo) {
    ScopedTempDir tmp("shared_lib");
    const std::string version = LBUG_EXTENSION_VERSION;
    const std::string platform = getPlatform();

    auto sharedLibPath = tmp.path() / version / platform / "common" / "libduckdb.so";
    auto loaderPath =
        tmp.path() / version / platform / "duckdb" / "libduckdb_loader.lbug_extension";
    auto installerPath =
        tmp.path() / version / platform / "duckdb" / "libduckdb_installer.lbug_extension";
    writeFile(sharedLibPath, "shared");
    writeFile(loaderPath, "loader");
    writeFile(installerPath, "installer");

    auto sharedInfo = ExtensionUtils::getSharedLibRepoInfo("libduckdb.so", tmp.path().string());
    EXPECT_TRUE(ExtensionUtils::isLocalRepoInfo(sharedInfo));
    EXPECT_EQ(fs::path(sharedInfo.hostPath), sharedLibPath);

    auto loaderInfo = ExtensionUtils::getExtensionLoaderRepoInfo("duckdb", tmp.path().string());
    EXPECT_TRUE(ExtensionUtils::isLocalRepoInfo(loaderInfo));
    EXPECT_EQ(fs::path(loaderInfo.hostPath), loaderPath);

    auto installerInfo =
        ExtensionUtils::getExtensionInstallerRepoInfo("duckdb", tmp.path().string());
    EXPECT_TRUE(ExtensionUtils::isLocalRepoInfo(installerInfo));
    EXPECT_EQ(fs::path(installerInfo.hostPath), installerPath);
}
