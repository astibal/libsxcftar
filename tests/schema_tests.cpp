#include <gtest/gtest.h>
#include <detail/crypto.hpp>
#include <service/cfgapi/cfg_archive.hpp>
#include <service/cfgapi/cfg_archive_session.hpp>
#include <service/cfgapi/cfg_exposure.hpp>
#include <service/cfgapi/cfg_pack.hpp>
#include <filesystem>
#include <fstream>
#include <type_traits>
#include <unistd.h>

using namespace sx::cfg;
namespace {

static_assert(!std::is_invocable_v<decltype(&CfgManifest::canonical)>);
static_assert(!std::is_invocable_v<decltype(&CfgManifest::validate), const CfgTar&>);
static_assert(!std::is_invocable_v<decltype(&CfgArchive::open), CfgArchive::Paths>);
static_assert(!std::is_invocable_v<decltype(&CfgPack::build), const CfgPack::Input&>);

ArchiveSchema app_schema() {
    ArchiveSchema schema;
    schema.format = "app-config";
    schema.version = 7;
    schema.required_files = {"app.cfg"};
    schema.optional_files = {"logging.cfg"};
    schema.allowed_directories = {"certs/", "templates/"};
    schema.main_config = "app.cfg";
    return schema;
}

CfgTar app_archive() {
    CfgTar archive;
    archive.add("manifest.json", CfgManifest::canonical(app_schema()));
    // This is deliberately not libconfig syntax: the application owns parsing.
    archive.add("app.cfg", "application configuration");
    archive.add("certs/key.bin", std::string("\0\xff", 2));
    return archive;
}

class SchemaTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::string pattern = "/tmp/cftar-schema-XXXXXX";
        const auto* created = ::mkdtemp(pattern.data());
        ASSERT_NE(created, nullptr);
        root = created;
        file = root + "/app.cftar";
    }
    void TearDown() override { std::filesystem::remove_all(root); }
    std::string root, file;
};

TEST(ArchiveSchema, RequiredOptionalAndRecursiveDirectories) {
    auto schema = app_schema();
    auto archive = app_archive();
    EXPECT_NO_THROW(CfgManifest::validate(schema, archive));
    archive.add("logging.cfg", "logging");
    archive.add("templates/nested/page.txt", "hello");
    EXPECT_NO_THROW(CfgManifest::validate(schema, archive));
    archive.add("certs-evil/key", "no");
    EXPECT_THROW(CfgManifest::validate(schema, archive), CfgTarError);
    archive.remove("certs-evil/key");
    archive.remove("app.cfg");
    EXPECT_THROW(CfgManifest::validate(schema, archive), CfgTarError);
}

TEST(ArchiveSchema, ManagedPathsProtectOnlyArchiveControlFiles) {
    auto schema = app_schema();
    schema.allowed_root_extensions = {".service"};
    EXPECT_TRUE(schema.is_managed_path("logging.cfg"));
    EXPECT_TRUE(schema.is_managed_path("worker.service"));
    EXPECT_TRUE(schema.is_managed_path("certs/key.bin"));
    EXPECT_FALSE(schema.is_managed_path("manifest.json"));
    EXPECT_FALSE(schema.is_managed_path("app.cfg"));
    EXPECT_FALSE(schema.is_managed_path("outside/file"));
}

TEST(ArchiveSchema, RejectsWrongIdentityAndOversizedIntegerVersion) {
    auto archive = app_archive();
    EXPECT_THROW(CfgManifest::validate(smithproxy_schema(), archive), CfgTarError);
    for (const auto* manifest : {
        R"({"format":"other","version":7})",
        R"({"format":"app-config","version":8})",
        R"({"format":"app-config","version":4294967303})",
        R"({"format":"app-config","version":-1})",
        R"({"format":"app-config","version":7,"extra":true})"}) {
        archive.replace("manifest.json", manifest);
        EXPECT_THROW(CfgManifest::validate(app_schema(), archive), CfgTarError);
    }
}

TEST(ArchiveSchema, InvalidDefinitionsAndSafetyCannotBeOverridden) {
    EXPECT_THROW(CfgManifest::canonical(ArchiveSchema{}), CfgTarError);
    auto schema = app_schema();
    schema.version = 0;
    EXPECT_THROW(schema.validate(), CfgTarError);
    schema = app_schema();
    schema.main_config = "missing-role.cfg";
    EXPECT_THROW(schema.validate(), CfgTarError);
    for (const auto* path : {"../escape", "/absolute", "a//b", "a/./b", "a\\b", "manifest.json"}) {
        schema = app_schema();
        schema.optional_files = {path};
        EXPECT_THROW(schema.validate(), CfgTarError) << path;
    }
    for (const auto* directory : {"", "/", "../", "certs", "certs//", "manifest.json/"}) {
        schema = app_schema();
        schema.allowed_directories = {directory};
        EXPECT_THROW(schema.validate(), CfgTarError) << directory;
    }
    schema = app_schema();
    schema.allowed_root_extensions = {".cfg/../bad"};
    EXPECT_THROW(schema.validate(), CfgTarError);
    schema = app_schema();
    schema.directory_descriptions = {{"unknown/", "description"}};
    EXPECT_THROW(schema.validate(), CfgTarError);
    auto archive = app_archive();
    EXPECT_THROW(archive.add("certs/../escape", "bad"), CfgTarError);
    CfgTar::Limits limits;
    limits.max_file_size = 2;
    CfgTar bounded(limits);
    EXPECT_THROW(bounded.add("app.cfg", "oversize"), CfgTarError);
}

TEST(ArchiveSchema, ContentValidatorRunsAfterStructuralValidation) {
    auto schema = app_schema();
    unsigned calls = 0;
    schema.validate_content = [&](const CfgTar& archive) {
        ++calls;
        if (archive.at("app.cfg").data != "approved") throw CfgTarError("invalid application config");
    };
    auto archive = app_archive();
    EXPECT_THROW(CfgManifest::validate(schema, archive), CfgTarError);
    EXPECT_EQ(calls, 1u);
    archive.replace("app.cfg", "approved");
    EXPECT_NO_THROW(CfgManifest::validate(schema, archive));
    archive.add("forbidden", "data");
    EXPECT_THROW(CfgManifest::validate(schema, archive), CfgTarError);
    EXPECT_EQ(calls, 2u);
}

TEST_F(SchemaTest, PreserveMemberOrderForBackupsAndRejectConcurrentRepacking) {
    const auto canonical = app_archive().write();
    // The first two small files each occupy one header and one data block.
    constexpr std::size_t member = 2 * 512;
    const auto reordered = canonical.substr(member, member) + canonical.substr(0, member)
                         + canonical.substr(2 * member);
    ASSERT_NE(reordered, canonical);
    ASSERT_EQ(CfgTar::read(reordered).write(), canonical);
    std::ofstream(file, std::ios::binary) << reordered;

    auto source = CfgArchive::open(app_schema(), {file, {}});
    auto explicit_source = CfgArchive::open(app_schema(), {{}, {}, std::nullopt, file});
    auto session = CfgArchiveSession::open(app_schema(), file);
    session.put("logging.cfg", "debug");

    // Another writer publishes identical files in a different byte generation.
    std::ofstream(file, std::ios::binary) << canonical;
    EXPECT_TRUE(source.archive_payload() == reordered);
    EXPECT_TRUE(explicit_source.archive_payload() == reordered);
    const auto digest = sx::cftar::crypto::sha256(reordered);
    ASSERT_TRUE(digest);
    EXPECT_EQ(source.info().content_hash, "sha256:" + *digest);
    EXPECT_EQ(CfgArchive::inspect_archive(app_schema(), reordered).content_hash, source.info().content_hash);
    EXPECT_TRUE(source.prepare_save("new").previous == reordered);
    EXPECT_TRUE(source.prepare_resource("logging.cfg", "debug").previous == reordered);
    EXPECT_THROW(session.save(), CfgTarError);
    EXPECT_TRUE(CfgArchive::open(app_schema(), {file, {}}).archive_payload() == canonical);
}

TEST_F(SchemaTest, ReloadTracksExactPaddingUntilSuccessfulAdoption) {
    const auto padded = app_archive().write() + std::string(10240, '\0');
    auto source = CfgArchive::read_archive(app_schema(), file, padded);
    auto saved = source.prepare_save("updated");
    EXPECT_TRUE(saved.previous == padded);
    EXPECT_THROW(source.accept_saved_archive("broken"), CfgTarError);
    EXPECT_TRUE(source.archive_payload() == padded);

    const auto published = saved.replacement + std::string(512, '\0');
    source.accept_saved_archive(published);
    EXPECT_EQ(source.main_config(), "updated");
    EXPECT_TRUE(source.prepare_resource("logging.cfg", "debug").previous == published);
    auto next = source.prepare_save("next");
    source.accept_saved_main("next");
    EXPECT_TRUE(source.archive_payload() == next.replacement);
}

TEST_F(SchemaTest, ArchiveOperationsUseAnOwnedSchemaAndKeepFailedAdoptionAtomic) {
    auto schema = app_schema();
    schema.validate_content = [](const CfgTar& archive) {
        if (archive.at("app.cfg").data == "invalid") throw CfgTarError("invalid content");
    };
    auto source = CfgArchive::read_archive(schema, file, app_archive().write());
    schema.required_files.push_back("external-change");
    EXPECT_EQ(source.info().format_version, 7u);
    EXPECT_EQ(source.main_config(), "application configuration");
    EXPECT_THROW(source.startup_config(), CfgTarError);
    EXPECT_EQ(source.resolve("certs/key.bin", "").content(), std::string("\0\xff", 2));
    EXPECT_EQ(source.resources("certs/"), std::vector<std::string>{"certs/key.bin"});
    EXPECT_THROW(source.accept_saved_main("invalid"), CfgTarError);
    EXPECT_EQ(source.main_config(), "application configuration");
    auto saved = source.prepare_save("updated");
    source.accept_saved_archive(saved.replacement);
    EXPECT_EQ(source.main_config(), "updated");
    saved = source.prepare_resource("logging.cfg", "debug");
    source.accept_saved_archive(saved.replacement);
    saved = source.prepare_resource("logging.cfg", std::nullopt);
    source.accept_saved_archive(saved.replacement);
    EXPECT_FALSE(source.archive().contains("logging.cfg"));
    EXPECT_THROW(source.prepare_resource("outside/file", "bad"), CfgTarError);
    EXPECT_EQ(CfgArchive::inspect_archive(app_schema(), source.archive_payload()).format_version, 7u);
    source.archive().write_file(file);
    EXPECT_EQ(CfgArchive::open(app_schema(), {file, root + "/absent.cfg"}).main_config(), "updated");
}

TEST_F(SchemaTest, SessionSaveReloadAndExposureUseTheSelectedSchema) {
    app_archive().write_file(file);
    auto schema = app_schema();
    auto session = CfgArchiveSession::open(schema, file);
    schema.allowed_directories.clear();
    session.put("certs/second.bin", "second");
    session.put("logging.cfg", "debug");
    session.remove("logging.cfg");
    EXPECT_THROW(session.remove("app.cfg"), CfgTarError);
    EXPECT_THROW(session.put("smithproxy.cfg", "unexpected"), CfgTarError);
    EXPECT_THROW(session.put("manifest.json", "{}"), CfgTarError);
    session.save();
    EXPECT_FALSE(session.dirty());
    auto reloaded = CfgArchiveSession::open(app_schema(), file);
    EXPECT_EQ(reloaded.entry("certs/second.bin").data, "second");
    EXPECT_TRUE(std::filesystem::exists(file + ".previous.bak.cftar"));
    CfgExposureRegistry exposures;
    const auto exposed = exposures.expose(app_schema(), reloaded.archive(), "certs");
    EXPECT_TRUE(std::filesystem::exists(exposed.filesystem_path + "/second.bin"));
    EXPECT_THROW(CfgRuntimeTree::create(smithproxy_schema(), reloaded.archive()), CfgTarError);
}

TEST_F(SchemaTest, SessionValidatorCannotContaminateWorkingCopy) {
    app_archive().write_file(file);
    auto schema = app_schema();
    schema.validate_session = [](const CfgTar& archive) {
        if (archive.at("app.cfg").data == "invalid") throw CfgTarError("invalid edit");
    };
    auto session = CfgArchiveSession::open(schema, file);
    EXPECT_THROW(session.put("app.cfg", "invalid"), CfgTarError);
    EXPECT_FALSE(session.dirty());
    EXPECT_EQ(session.entry("app.cfg").data, "application configuration");
}

TEST_F(SchemaTest, PackMigrateAndRoleFreeArchivesAreGeneric) {
    std::ofstream(root + "/input") << "application configuration";
    std::filesystem::create_directory(root + "/certs");
    std::ofstream(root + "/certs/key") << "key";
    CfgPack::Input input;
    input.files.push_back({"app.cfg", root + "/input"});
    input.directories.push_back({"certs", root + "/certs"});
    auto schema = app_schema();
    schema.main_config.clear(); // No implicit main/startup filenames needed.
    auto archive = CfgPack::build(schema, input);
    EXPECT_FALSE(archive.contains("smithproxy.cfg"));
    EXPECT_FALSE(archive.contains("certs/resource.json"));
    EXPECT_NO_THROW(CfgManifest::validate(schema, archive));
    EXPECT_TRUE(CfgPack::migrate(schema, {input, file}));
    EXPECT_FALSE(CfgPack::migrate(schema, {input, file}));
    EXPECT_THROW(CfgPack::migrate(smithproxy_schema(), {input, file}), CfgTarError);
    EXPECT_THROW(CfgPack::retire_smithproxy_legacy_tree(schema, root, "app.cftar", "backup.tar"), CfgTarError);
    EXPECT_TRUE(std::filesystem::exists(root + "/input"));
    input.main_config = root + "/input";
    EXPECT_THROW(CfgPack::build(schema, input), CfgTarError);
    input.files.clear();
    schema.main_config = "app.cfg";
    schema.directory_descriptions = {{"certs/", "quoted \"description\"\nline"}};
    archive = CfgPack::build(schema, input);
    EXPECT_TRUE(archive.contains("certs/resource.json"));
    EXPECT_EQ(archive.at("app.cfg").data, "application configuration");
}

} // namespace
