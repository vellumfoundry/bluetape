// Desktop-only storage tests. All writes are confined to a fresh directory in the checkout.
#include "../src/wav_export.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;
using bts::ExportDestination;
using bts::ExportMounts;
using bts::ExportStorage;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

struct Scratch
{
    std::string root;
    Scratch()
    {
        char pattern[] = ".test-export-XXXXXX";
        CHECK(::mkdtemp(pattern));
        root = pattern;
    }
    ~Scratch() { fs::remove_all(root); }

    std::string directory(const std::string& leaf) const
    {
        const auto path = root + "/" + leaf;
        CHECK(fs::create_directory(path));
        return path;
    }
};

static std::string read(const std::string& path)
{
    std::string data;
    CHECK(mpc::readTextFile(path, data));
    return data;
}

static void testMountTables()
{
    const auto gen1 = bts::parseExportMounts(
        "/dev/mmcblk0p1 /media/az01-internal vfat rw 0 0\n"
        "/dev/mmcblk0p2 /media/acvs-content ext4 rw 0 0\n"
        "/dev/mmcblk0p3 /media/AZ01-internal-system ext4 rw 0 0\n"
        "/dev/sda1 /media/locked exfat ro,nosuid 0 0\n");
    CHECK(gen1.external.empty());
    CHECK(gen1.internal == std::vector<std::string>{"/media/az01-internal"});
    const auto gen1sd = bts::parseExportMounts("/dev/mmcblk0p5 /media/az01-internal-sd-1 vfat rw,noexec 0 0");
    CHECK(gen1sd.external.empty());
    CHECK(gen1sd.internal == std::vector<std::string>{"/media/az01-internal-sd-1"});
    const auto gen2 = bts::parseExportMounts(
        "/dev/mmcblk0p2 /storage ext4 nosuid,rw 0 0\n"
        "/dev/mmcblk0p2 /media/alias ext4 rw 0 0\n"
        "/dev/sda1 /media/My\\040USB exfat noexec,rw,nodev 0 0\n");
    CHECK(gen2.internal == std::vector<std::string>{"/storage"});
    CHECK(gen2.external == std::vector<std::string>{"/media/My USB"});

    const std::string a = "/dev/sda1 /media/Zed vfat rw,nosuid 0 0\n";
    const std::string b = "/dev/sdb1 /media/Aardvark exfat rw,noexec 0 0\n";
    const auto newer = bts::parseExportMounts(b + "/dev/nvme0n1 /nvme ext4 rw 0 0\n" + a);
    CHECK(newer.internal == std::vector<std::string>{"/nvme"});
    CHECK(newer.external == (std::vector<std::string>{"/media/Zed", "/media/Aardvark"}));
    CHECK(newer.external == bts::parseExportMounts(a + b).external);
    const auto mixed = bts::parseExportMounts(
        "/dev/a /media/az01-internal ext4 rw 0 0\n/dev/b /storage ext4 rw 0 0\n/dev/c /nvme ext4 rw 0 0");
    CHECK(mixed.internal == (std::vector<std::string>{"/nvme", "/storage", "/media/az01-internal"}));

    const auto bad = bts::parseExportMounts(
        "malformed\n/dev/a /storage ext4 ro 0 0\n/dev/b /nvme ext4 errors=remount-ro 0 0\n"
        "/dev/c /media/.. ext4 rw 0 0\n/dev/d /media/foo/bar ext4 rw 0 0\n"
        "/dev/e /media/part\\000x ext4 rw 0 0\n/dev/f /media/blank ext4 notrw 0 0\n"
        "/dev/g /media/ACVS-Synths ext4 rw 0 0\n/dev/h /media/bad vfat rw,ro 0 0\n"
        "none /media/tmp tmpfs rw 0 0\n/dev/i /media/ vfat rw 0 0\n");
    CHECK(bad.external.empty() && bad.internal.empty());
    CHECK(bts::parseExportMounts("").internal.empty());
}

static void testDestinationSelection(const Scratch& tmp)
{
    const auto bad = tmp.directory("blocked");
    const auto ext = tmp.directory("my USB");
    const auto internal = tmp.directory("Internal");
    const auto plugin = tmp.directory("Plugin Folder");
    const ExportMounts mounts{{tmp.root + "/missing", bad, ext}, {tmp.root + "/absent", internal}};
    std::ofstream(bad + "/Samples") << "do not truncate";
    auto preview = bts::resolveExportDir(mounts, plugin, true, 1, false);
    CHECK(preview.dir == ext + "/Samples" && !fs::exists(preview.dir));
    CHECK(!fs::exists(tmp.root + "/missing"));
    auto chosen = bts::resolveExportDir(mounts, plugin, true, 1, true);
    CHECK(chosen.storage == ExportStorage::External && chosen.dir == preview.dir);
    CHECK(fs::is_directory(chosen.dir) && read(bad + "/Samples") == "do not truncate");
    CHECK(chosen.label() == "MY USB" && chosen.savedStatus(true, "A.wav") == "SAVED MY USB: A.wav");
    CHECK(bts::formatHumanExportPath(chosen, chosen.dir + "/Kit") == "MY USB / Samples/Kit/");
    fs::create_directory_symlink(fs::absolute(internal), bad + "/Drum Kits");
    CHECK(bts::resolveExportDir(mounts, plugin, true, 2, true).dir == ext + "/Drum Kits");
    if (::geteuid() != 0)
    {
        fs::permissions(chosen.dir, fs::perms::owner_read | fs::perms::owner_exec);
        const auto blocked = bts::resolveExportDir(mounts, plugin, true, 1, true);
        fs::permissions(chosen.dir, fs::perms::owner_all);
        CHECK(blocked.storage == ExportStorage::Internal && blocked.dir == internal + "/Samples");
    }
    const auto direct = bts::resolveExportDir(mounts, plugin, false, 3, true);
    CHECK(direct.storage == ExportStorage::Internal && direct.dir == internal);
    CHECK(bts::formatHumanExportPath(direct, direct.dir) == "INTERNAL /");
    const auto noExt = bts::resolveExportDir({{}, {internal}}, plugin, true, 0, true);
    CHECK(noExt.dir == internal + "/BT Sampler Exports");
    CHECK(noExt.savedStatus(true, "A.wav") == "NO EXT DRIVE: SAVED INTERNAL");
    CHECK(noExt.savedStatus(false, "A.wav") == "SAVED INTERNAL: A.wav");
    for (int preset = 0; preset < 4; ++preset)
    {
        const auto fallback = bts::resolveExportDir({}, plugin, true, preset, true);
        CHECK(fallback.storage == ExportStorage::Plugin && fallback.dir == plugin + "/Exports");
        CHECK(bts::formatHumanExportPath(fallback, fallback.dir) == plugin + "/Exports/");
        CHECK(fallback.savedStatus(true, "A").find("PLUGIN/EXPORTS") != std::string::npos);
        CHECK(fallback.savedStatus(false, "A").find("NO INT") == 0);
    }
    CHECK(bts::resolveExportDir({}, "", true, 0, true).storage == ExportStorage::None);
    CHECK(bts::resolveExportDir({{ext}, {}}, "", false, 0, true).dir.empty());
    CHECK(bts::resolveExportDir({}, bad + "/Samples", false, 0, true).dir.empty());
    for (const std::string root : {"/nvme", "/storage", "/media/az01-internal", "/media/az01-internal-sd"})
    {
        ExportDestination d{ExportStorage::Internal, root, root + "/Samples"};
        CHECK(bts::formatHumanExportPath(d, d.dir) == "INTERNAL / Samples/");
    }
    const ExportDestination longName{ExportStorage::External, "/media/abcdefghijklmnop", ""};
    CHECK(longName.label() == "ABCDEFGHIJKLMN");
    CHECK(longName.savedStatus(true, std::string(40, 'x')).size() == 31);
    CHECK(bts::exportDisplayPrefix("1234567890123é", 14) == "1234567890123");
}

static void testExclusiveWrites(const Scratch& tmp)
{
    const auto dir = tmp.directory("outputs");
    const int16_t pcm[] = {1, -1, 2, -2, 3, -3, 4, -4};
    std::ofstream(dir + "/take_001.xpm") << "original kit";
    std::ofstream(dir + "/take_002.wav") << "original audio";
    fs::create_symlink("missing", dir + "/take_003.wav");
    std::string base, wav;
    CHECK(bts::writeUniqueWavFile(dir, "take", pcm, 4, 48000, base, wav));
    CHECK(wav == "take_004.wav" && read(dir + "/" + wav).size() == 60);
    CHECK(bts::writeTrimmedWavFile(dir, "take", pcm, 4, 48000, base, wav));
    CHECK(wav == "take_005.wav");
    CHECK(bts::exportRingBufferWav(dir, pcm, 4, 7, 4, 44100, "take") == "take_006");
    const auto wrapped = read(dir + "/take_006.wav");
    CHECK(wrapped.size() == 60 && wrapped[44] == 4 && wrapped[48] == 1);
    CHECK(read(dir + "/take_001.xpm") == "original kit" && read(dir + "/take_002.wav") == "original audio");
    CHECK(fs::is_symlink(dir + "/take_003.wav") && !fs::exists(dir + "/missing"));
    CHECK(!bts::writeUniqueWavFile(dir, "../escape", pcm, 4, 48000, base, wav));
    CHECK(!bts::writeUniqueWavFile(dir, "bad_rate", pcm, 4, 0, base, wav));
    CHECK(!fs::exists(dir + "/bad_rate_001.wav"));
    CHECK(bts::resolveKitExportDir(dir, "", true).empty());
    CHECK(bts::resolveKitExportDir(dir, "../escape", true).empty());
    CHECK(bts::resolveKitExportDir(dir, "Kit", true) == dir + "/Kit");
    CHECK(bts::resolveKitExportDir(dir, "Kit", true).empty());
    CHECK(bts::pickUniqueKitName(dir, "take", false) == "take_007");

    for (int i = 1; i <= 999; ++i)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "/full_%03d.wav", i);
        CHECK(std::ofstream(dir + name).good());
    }
    std::ofstream(dir + "/full_latest.wav") << "keep";
    CHECK(bts::pickUniqueKitName(dir, "full", true).empty());
    CHECK(!bts::writeUniqueWavFile(dir, "full", pcm, 4, 48000, base, wav));
    CHECK(read(dir + "/full_latest.wav") == "keep");
}

static void testKitUpdates(const Scratch& tmp)
{
    const auto dir = tmp.directory("Kit_001");
    const auto path = dir + "/Kit_001.xpm";
    std::array<bts::KitPadSlot, 64> pads{};
    pads[0] = {true, "Song_001", "Song_001.wav", 0, 3200, -3.5f, -6.0f, true, true, true};
    CHECK(bts::writeKitProgramXpm(path, "Kit_001", pads));
    const auto original = read(path);
    CHECK(original.find("<Volume>0.501187</Volume>") != std::string::npos);
    CHECK(original.find("<TuneFine>-50</TuneFine>") != std::string::npos);
    CHECK(!bts::canReuseKit(tmp.root, dir, "Kit_001", pads));
    std::ofstream(dir + "/Song_001.wav") << "sample";
    CHECK(bts::canReuseKit(tmp.root, dir, "Kit_001", pads));
    CHECK(bts::canReuseKit(dir, dir, "Kit_001", pads));
    CHECK(!bts::canReuseKit(tmp.root + "/Kit", dir, "Kit_001", pads));
    CHECK(!bts::canReuseKit(tmp.root, dir, "../Kit_001", pads));
    auto added = pads;
    added[16] = added[0];
    auto invalid = pads;
    invalid[0].wavFileName = "../Song_001.wav";
    CHECK(!bts::canReuseKit(tmp.root, dir, "Kit_001", invalid));
    CHECK(!bts::writeKitProgramXpm(path, "Kit_001", invalid, &pads));
    CHECK(read(path) == original);
    CHECK(!bts::writeKitProgramXpm(path, "Kit_001", added));
    CHECK(read(path) == original);
    CHECK(bts::writeKitProgramXpm(path, "Kit_001", added, &pads));
    CHECK(read(path) != original);
    CHECK(!bts::writeKitProgramXpm(path, "Kit_001", added, &pads));
    CHECK(bts::writeKitProgramXpm(path, "Kit_001", pads, &added));
    CHECK(read(path) == original);
    std::ofstream(path + ".tmp") << "another job";
    CHECK(!bts::writeKitProgramXpm(path, "Kit_001", added, &pads));
    CHECK(read(path + ".tmp") == "another job" && read(path) == original);
    fs::remove(path + ".tmp");
    std::ofstream(path) << "manual edit";
    CHECK(!bts::writeKitProgramXpm(path, "Kit_001", added, &pads));
    CHECK(read(path) == "manual edit" && !fs::exists(path + ".tmp"));
}

int main()
{
    try
    {
        Scratch tmp;
        testMountTables();
        testDestinationSelection(tmp);
        testExclusiveWrites(tmp);
        testKitUpdates(tmp);
        std::puts("[PASS] Export mounts, fallback, labels, WAV safety and kit updates");
        return 0;
    }
    catch (const std::exception& err)
    {
        std::fprintf(stderr, "Export test failed: %s\n", err.what());
        return 1;
    }
}
