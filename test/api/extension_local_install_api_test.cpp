#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include "extension/extension.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include <format>

using namespace lbug::extension;
using namespace lbug::main;
namespace fs = std::filesystem;

namespace lbug {
namespace testing {

namespace {

class ScopedTestWorkspace {
public:
    explicit ScopedTestWorkspace(const std::string& name) {
        root = fs::temp_directory_path() / ("lbug_ext_api_test_" + name);
        fs::remove_all(root);
        homeDir = root / "home";
        repoDir = root / "repo";
        fs::create_directories(homeDir);
        fs::create_directories(repoDir);
    }

    ~ScopedTestWorkspace() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    std::string homeStr() const { return homeDir.generic_string(); }
    std::string repoStr() const { return repoDir.generic_string(); }

    fs::path root;
    fs::path homeDir;
    fs::path repoDir;
};

void writeBinaryFile(const fs::path& filePath, const std::string& content) {
    fs::create_directories(filePath.parent_path());
    std::ofstream out(filePath, std::ios::binary);
    ASSERT_TRUE(out.is_open()) << "Failed to create test file: " << filePath;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string readBinaryFile(const fs::path& filePath) {
    std::ifstream in(filePath, std::ios::binary);
    EXPECT_TRUE(in.is_open()) << "Failed to read file: " << filePath;
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::unique_ptr<Connection> createConnectionWithHome(Database& db, const std::string& homeDir) {
    auto conn = std::make_unique<Connection>(&db);
    auto res = conn->query(std::format("CALL home_directory = '{}';", homeDir));
    EXPECT_TRUE(res->isSuccess()) << res->toString();
    return conn;
}

} // namespace

TEST(ExtensionLocalInstallAPITest, LoadMissingOfficialExtensionIncludesDiagnosticPath) {
    ScopedTestWorkspace ws("load_diag");
    Database db(":memory:", SystemConfig());
    auto conn = createConnectionWithHome(db, ws.homeStr());

    auto res = conn->query("LOAD EXTENSION fts;");
    ASSERT_FALSE(res->isSuccess());
    auto err = res->getErrorMessage();
    auto expectedPath =
        ExtensionUtils::getLocalPathForExtensionLib(conn->getClientContext(), "fts");

    EXPECT_NE(err.find("Extension: fts is an official extension and has not been installed."),
        std::string::npos)
        << err;
    EXPECT_NE(err.find(expectedPath), std::string::npos) << err;
    EXPECT_NE(err.find(LBUG_EXTENSION_VERSION), std::string::npos) << err;
    EXPECT_NE(err.find(getPlatform()), std::string::npos) << err;
    EXPECT_NE(err.find("INSTALL fts FROM"), std::string::npos) << err;
    EXPECT_NE(err.find("LOAD EXTENSION '<path>'"), std::string::npos) << err;
}

TEST(ExtensionLocalInstallAPITest, InstallFromSingleLocalFileForceUpdateAndUninstall) {
    ScopedTestWorkspace ws("single_file");
    Database db(":memory:", SystemConfig());
    auto conn = createConnectionWithHome(db, ws.homeStr());

    // Simulate issue #1787's flat file name without `lib` prefix.
    auto srcFile = ws.repoDir / "fts.lbug_extension";
    writeBinaryFile(srcFile, "extension-payload-v1");

    auto installRes = conn->query(std::format("INSTALL fts FROM '{}';", srcFile.generic_string()));
    ASSERT_TRUE(installRes->isSuccess()) << installRes->toString();

    auto installedPath =
        fs::path(ExtensionUtils::getLocalPathForExtensionLib(conn->getClientContext(), "fts"));
    ASSERT_TRUE(fs::exists(installedPath));
    EXPECT_EQ(readBinaryFile(installedPath), "extension-payload-v1");

    // Re-installing without FORCE skips overwriting.
    writeBinaryFile(srcFile, "extension-payload-v2");
    auto repeatRes = conn->query(std::format("INSTALL fts FROM '{}';", srcFile.generic_string()));
    ASSERT_TRUE(repeatRes->isSuccess()) << repeatRes->toString();
    EXPECT_EQ(readBinaryFile(installedPath), "extension-payload-v1");

    // FORCE INSTALL overwrites with the updated local copy.
    auto forceRes =
        conn->query(std::format("FORCE INSTALL fts FROM '{}';", srcFile.generic_string()));
    ASSERT_TRUE(forceRes->isSuccess()) << forceRes->toString();
    EXPECT_EQ(readBinaryFile(installedPath), "extension-payload-v2");

    // FORCE INSTALL self-copy from the managed directory succeeds (closes source stream before
    // rename).
    auto selfForceRes =
        conn->query(std::format("FORCE INSTALL fts FROM '{}';", installedPath.generic_string()));
    ASSERT_TRUE(selfForceRes->isSuccess()) << selfForceRes->toString();
    EXPECT_EQ(readBinaryFile(installedPath), "extension-payload-v2");

    // UNINSTALL removes the managed copy and leaves the source file untouched.
    auto uninstallRes = conn->query("UNINSTALL fts;");
    ASSERT_TRUE(uninstallRes->isSuccess()) << uninstallRes->toString();
    EXPECT_FALSE(fs::exists(installedPath));
    EXPECT_TRUE(fs::exists(srcFile));
    EXPECT_EQ(readBinaryFile(srcFile), "extension-payload-v2");
}

TEST(ExtensionLocalInstallAPITest, InstallFromPackagerAndMirrorDirectoryAndFileURI) {
    ScopedTestWorkspace ws("dir_and_uri");
    Database db(":memory:", SystemConfig());
    auto conn = createConnectionWithHome(db, ws.homeStr());

    const std::string version = LBUG_EXTENSION_VERSION;
    const std::string platform = getPlatform();

    // Packager layout (issue #1000): <dir>/<version>/<platform>/<name>/lib<name>.lbug_extension
    auto packagerFile = ws.repoDir / version / platform / "json" / "libjson.lbug_extension";
    writeBinaryFile(packagerFile, "packager-json-binary");

    auto res1 = conn->query(std::format("INSTALL json FROM '{}';", ws.repoStr()));
    ASSERT_TRUE(res1->isSuccess()) << res1->toString();
    auto installedJson =
        fs::path(ExtensionUtils::getLocalPathForExtensionLib(conn->getClientContext(), "json"));
    ASSERT_TRUE(fs::exists(installedJson));
    EXPECT_EQ(readBinaryFile(installedJson), "packager-json-binary");

    // Mirror layout via file:// URI: <dir>/v<version>/<platform>/<name>/lib<name>.lbug_extension
    auto mirrorFile =
        ws.repoDir / ("v" + version) / platform / "vector" / "libvector.lbug_extension";
    writeBinaryFile(mirrorFile, "mirror-vector-binary");

    auto fileURI =
        ws.repoStr().starts_with('/') ? ("file://" + ws.repoStr()) : ("file:///" + ws.repoStr());
    auto res2 = conn->query(std::format("INSTALL vector FROM '{}';", fileURI));
    ASSERT_TRUE(res2->isSuccess()) << res2->toString();
    auto installedVector =
        fs::path(ExtensionUtils::getLocalPathForExtensionLib(conn->getClientContext(), "vector"));
    ASSERT_TRUE(fs::exists(installedVector));
    EXPECT_EQ(readBinaryFile(installedVector), "mirror-vector-binary");
}

TEST(ExtensionLocalInstallAPITest, InstallFromTildePathUsesHomeDirectory) {
    ScopedTestWorkspace ws("tilde_home");
    Database db(":memory:", SystemConfig());
    auto conn = createConnectionWithHome(db, ws.homeStr());

    auto srcFile = ws.homeDir / "offline_bundle" / "libfts.lbug_extension";
    writeBinaryFile(srcFile, "tilde-fts-binary");

    auto res = conn->query("INSTALL fts FROM '~/offline_bundle/libfts.lbug_extension';");
    ASSERT_TRUE(res->isSuccess()) << res->toString();
    auto installedPath =
        fs::path(ExtensionUtils::getLocalPathForExtensionLib(conn->getClientContext(), "fts"));
    ASSERT_TRUE(fs::exists(installedPath));
    EXPECT_EQ(readBinaryFile(installedPath), "tilde-fts-binary");
}

TEST(ExtensionLocalInstallAPITest, LocalInstallErrorsAreClearAndLeaveNoManagedDir) {
    ScopedTestWorkspace ws("error_cases");
    Database db(":memory:", SystemConfig());
    auto conn = createConnectionWithHome(db, ws.homeStr());

    // 1. Nonexistent local path.
    auto missingPath = (ws.root / "does_not_exist" / "libfts.lbug_extension").generic_string();
    auto res1 = conn->query(std::format("INSTALL fts FROM '{}';", missingPath));
    ASSERT_FALSE(res1->isSuccess());
    EXPECT_NE(res1->getErrorMessage().find("path does not exist"), std::string::npos)
        << res1->getErrorMessage();

    // 2. Empty local directory.
    auto res2 = conn->query(std::format("INSTALL fts FROM '{}';", ws.repoStr()));
    ASSERT_FALSE(res2->isSuccess());
    EXPECT_NE(res2->getErrorMessage().find("libfts.lbug_extension"), std::string::npos)
        << res2->getErrorMessage();
    EXPECT_NE(res2->getErrorMessage().find(LBUG_EXTENSION_VERSION), std::string::npos)
        << res2->getErrorMessage();

    // 3. Empty repo path and bare file:// URI.
    auto res3 = conn->query("INSTALL fts FROM '';");
    ASSERT_FALSE(res3->isSuccess());
    EXPECT_NE(res3->getErrorMessage().find("cannot be empty"), std::string::npos)
        << res3->getErrorMessage();

    auto res4 = conn->query("INSTALL fts FROM 'file://';");
    ASSERT_FALSE(res4->isSuccess());
    EXPECT_NE(res4->getErrorMessage().find("local path"), std::string::npos)
        << res4->getErrorMessage();

    // 4. Invalid file:// URI authority and %00 fail locally without attempting HTTP.
    auto res5 =
        conn->query("INSTALL fts FROM 'file://somehost/nonexistent/libfts.lbug_extension';");
    ASSERT_FALSE(res5->isSuccess());
    EXPECT_NE(res5->getErrorMessage().find("Invalid file:// URI"), std::string::npos)
        << res5->getErrorMessage();

    auto res6 = conn->query("INSTALL fts FROM 'file:///tmp/bad%00path/libfts.lbug_extension';");
    ASSERT_FALSE(res6->isSuccess());
    EXPECT_NE(res6->getErrorMessage().find("%00"), std::string::npos) << res6->getErrorMessage();

    // 5. Bare relative home_directory with ~/ fails locally rather than falling back to HTTP.
    auto relConn = createConnectionWithHome(db, "lbug_nonexistent_rel_home_dir");
    auto res7 = relConn->query("INSTALL fts FROM '~/bundle/libfts.lbug_extension';");
    ASSERT_FALSE(res7->isSuccess());
    EXPECT_NE(res7->getErrorMessage().find("path does not exist"), std::string::npos)
        << res7->getErrorMessage();

    // None of the failed installs should have left a managed extension directory behind.
    EXPECT_FALSE(fs::exists(conn->getClientContext()->getExtensionDir()));
}

} // namespace testing
} // namespace lbug
