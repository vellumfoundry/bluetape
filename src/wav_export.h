// wav_export.h - Exports captured BT audio as a 16-bit stereo WAV + MPC .xpm Drum Program.
//
// Always called from the background worker thread, NEVER from process().
// Resolve the requested storage once per job. The plugin's Exports folder is a last resort.

#ifndef BT_SAMPLER_WAV_EXPORT_H
#define BT_SAMPLER_WAV_EXPORT_H

#include "mpc_resources.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <locale>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace bts {

struct ExportSlice
{
    uint32_t startFrame = 0;
    uint32_t endFrame = 0;
    float    pitchSemis = 0.0f;
    float    levelDb = 0.0f;
    bool     reverse = false;
    bool     loop = false;
};

// Do not follow a pre-existing link in place of an export directory or sample.
inline bool writableExportDir(const std::string& path)
{
#if defined(_WIN32)
    const DWORD attr = GetFileAttributesA(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)
        && !(attr & FILE_ATTRIBUTE_REPARSE_POINT) && _access(path.c_str(), 2) == 0;
#else
    struct stat st{};
    return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)
        && ::access(path.c_str(), W_OK | X_OK) == 0;
#endif
}

inline bool createExportDir(const std::string& path)
{
#if defined(_WIN32)
    return _mkdir(path.c_str()) == 0;
#else
    return ::mkdir(path.c_str(), 0755) == 0;
#endif
}

inline bool ensureDir(const std::string& path)
{
    return !path.empty() && (createExportDir(path) || errno == EEXIST) && writableExportDir(path);
}

inline bool exportPathFree(const std::string& path)
{
#if defined(_WIN32)
    return GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES
        && GetLastError() == ERROR_FILE_NOT_FOUND;
#else
    struct stat st{};
    return ::lstat(path.c_str(), &st) != 0 && errno == ENOENT;
#endif
}

inline bool regularExportFile(const std::string& path)
{
#if defined(_WIN32)
    const DWORD attr = GetFileAttributesA(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
#else
    struct stat st{};
    return ::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

inline bool validExportToken(const std::string& token)
{
    return !token.empty() && token.size() <= 96 && std::all_of(token.begin(), token.end(),
        [](unsigned char c) { return std::isalnum(c) || c == '_'; });
}

// Only called on streams opened exclusively by this job. Buffered writes can fail at close.
inline bool finishExportFile(std::FILE* f, const std::string& path, bool ok)
{
    ok = ok && !std::ferror(f);
    if (std::fclose(f) != 0) ok = false;
    if (!ok) std::remove(path.c_str());
    return ok;
}

inline std::string sanitizeFileToken(const std::string& raw, size_t maxLen = 20)
{
    std::string out;
    out.reserve(maxLen);
    bool prevUnderscore = true;
    for (unsigned char c : raw)
    {
        if (std::isalnum(c))
        {
            out.push_back((char)c);
            prevUnderscore = false;
        }
        else if ((c == ' ' || c == '-' || c == '_') && !prevUnderscore && !out.empty())
        {
            out.push_back('_');
            prevUnderscore = true;
        }
        if (out.size() >= maxLen) break;
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}

struct KitPadSlot
{
    bool        active = false;
    std::string sampleBaseName;
    std::string wavFileName;
    uint32_t    startFrame = 0;
    uint32_t    endFrame = 0;
    float       pitchSemis = 0.0f;
    float       levelDb = 0.0f;
    bool        reverse = false;
    bool        loop = false;
    bool        chokeGroup = true;
};

// Render a complete 64-pad MPC OS 3.x Drum Program (.xpm) where each pad maps 1:1 from A01..D16
// to Instrument 1..64 (matching MPC 3.x native noteForPad: value0=0 .. value63=63 so Pad A01 = Inst 1,
// Pad B01 = Inst 17, Pad C01 = Inst 33, Pad D01 = Inst 49).
// Each pad can independently reference either a shared full-Grab WAV (non-destructive movable Start/End!)
// or its own trimmed WAV. Keep the exact file layout to recognize kits saved by older versions.
inline std::string kitProgramXml(const std::string& programName, const std::array<KitPadSlot, 64>& pads)
{
    if (!validExportToken(programName)) return {};
    std::ostringstream xml;
    xml.imbue(std::locale::classic());
    xml << std::fixed
        << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<MPCVObject>\n"
           "  <Version>\n"
           "    <File_Version>2.1</File_Version>\n"
           "    <Application>MPC-V</Application>\n"
           "    <Application_Version>3.10.1.0</Application_Version>\n"
           "    <Platform>Linux</Platform>\n"
           "  </Version>\n"
           "  <Program type=\"Drum\">\n"
           "    <ProgramName>" << programName << "</ProgramName>\n"
           "    <ProgramPads>{\"Universal\":{\"value0\":false}}</ProgramPads>\n"
           "    <Instruments>\n";

    for (int inst = 1; inst <= 128; ++inst)
    {
        int padIdx = inst - 1; // A01=1..A16=16, B01=17..B16=32, C01=33..C16=48, D01=49..D16=64!
        bool hasPad = (padIdx >= 0 && padIdx < 64
                       && pads[(size_t)padIdx].active
                       && !pads[(size_t)padIdx].wavFileName.empty()
                       && pads[(size_t)padIdx].endFrame > pads[(size_t)padIdx].startFrame);

        const bool choke = hasPad ? pads[(size_t)padIdx].chokeGroup : false;
        xml << "      <Instrument number=\"" << inst << "\">\n"
               "        <TriggerMode>0</TriggerMode>\n"
               "        <ZonePlay>1</ZonePlay>\n"
               "        <MuteGroup>" << (choke ? 1 : 0) << "</MuteGroup>\n"
               "        <Polyphony>" << (choke ? 1 : 8) << "</Polyphony>\n"
               "        <Layers>\n"
               "          <Layer number=\"1\">\n";
        if (hasPad)
        {
            const KitPadSlot& sl = pads[(size_t)padIdx];
            if (!validExportToken(sl.sampleBaseName) || sl.wavFileName != sl.sampleBaseName + ".wav"
                || !std::isfinite(sl.pitchSemis) || std::fabs(sl.pitchSemis) > 36.0f
                || !std::isfinite(sl.levelDb)) return {};
            float vol = (sl.levelDb <= -59.0f) ? 0.0f : std::max(0.0f, std::min(1.0f, std::pow(10.0f, sl.levelDb / 20.0f)));
            int tuneCoarse = std::max(-36, std::min(36, (int)std::trunc(sl.pitchSemis)));
            int tuneFine = std::max(-99, std::min(99, (int)std::lround((sl.pitchSemis - (float)tuneCoarse) * 100.0f)));
            xml << "            <Active>True</Active>\n"
                   "            <Volume>" << vol << "</Volume>\n"
                   "            <Pan>0.500000</Pan>\n"
                   "            <TuneCoarse>" << tuneCoarse << "</TuneCoarse>\n"
                   "            <TuneFine>" << tuneFine << "</TuneFine>\n"
                   "            <Direction>" << sl.reverse << "</Direction>\n"
                   "            <SampleName>" << sl.sampleBaseName << "</SampleName>\n"
                   "            <SampleFile>" << sl.wavFileName << "</SampleFile>\n"
                   "            <SliceIndex>129</SliceIndex>\n"
                   "            <SliceStart>" << sl.startFrame << "</SliceStart>\n"
                   "            <SliceEnd>" << sl.endFrame << "</SliceEnd>\n"
                   "            <SliceLoop>" << sl.loop << "</SliceLoop>\n"
                   "            <SliceLoopStart>" << sl.startFrame << "</SliceLoopStart>\n";
        }
        else
        {
            xml << "            <Active>False</Active>\n"
                   "            <SampleName></SampleName>\n"
                   "            <SampleFile></SampleFile>\n";
        }
        xml << "          </Layer>\n"
               "        </Layers>\n"
               "      </Instrument>\n";
    }

    xml << "    </Instruments>\n    <PadNoteMap>\n";
    for (int pad = 0; pad < 128; ++pad)
        xml << "      <Pad number=\"" << pad + 1 << "\"><Note>" << pad << "</Note></Pad>\n";
    xml << "    </PadNoteMap>\n  </Program>\n</MPCVObject>\n";
    return xml.good() ? xml.str() : std::string{};
}

inline bool kitFileMatches(const std::string& path, const std::string& expected)
{
    if (expected.empty() || !regularExportFile(path)) return false;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::string actual(expected.size(), '\0');
    bool same = std::fread(actual.data(), 1, actual.size(), f) == actual.size()
             && std::fgetc(f) == EOF && !std::ferror(f) && actual == expected;
    return std::fclose(f) == 0 && same;
}

// New Kit is always exclusive. Only explicit Add Kit and Undo may replace an existing
// program, and only if it still matches the last saved manifest byte for byte.
inline bool writeKitProgramXpm(const std::string& xpmPath, const std::string& programName,
                               const std::array<KitPadSlot, 64>& pads,
                               const std::array<KitPadSlot, 64>* previous = nullptr)
{
    const std::string xml = kitProgramXml(programName, pads);
    if (xml.empty()) return false;
    const std::string path = previous ? xpmPath + ".tmp" : xpmPath;
    std::FILE* f = std::fopen(path.c_str(), "wbx");
    if (!f) return false;
    if (!finishExportFile(f, path, std::fwrite(xml.data(), 1, xml.size(), f) == xml.size())) return false;
    if (!previous) return true;

    // The exclusive sibling temp also serializes updates from multiple plugin instances.
    if (kitFileMatches(xpmPath, kitProgramXml(programName, *previous)))
    {
#if defined(_WIN32)
        if (MoveFileExA(path.c_str(), xpmPath.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
#else
        if (std::rename(path.c_str(), xpmPath.c_str()) == 0) return true;
#endif
    }
    std::remove(path.c_str());
    return false;
}

inline bool writeMpcDrumProgramXpm(const std::string& xpmPath,
                                   const std::string& sampleBaseName,
                                   const std::string& wavFileName,
                                   const std::vector<ExportSlice>& slices,
                                   bool chokeGroup)
{
    std::array<KitPadSlot, 64> pads{};
    const int n = std::min<int>(64, (int)slices.size());
    for (int i = 0; i < n; ++i)
    {
        auto& dst = pads[(size_t)i];
        dst.active = (slices[(size_t)i].endFrame > slices[(size_t)i].startFrame);
        dst.sampleBaseName = sampleBaseName;
        dst.wavFileName = wavFileName;
        dst.startFrame = slices[(size_t)i].startFrame;
        dst.endFrame = slices[(size_t)i].endFrame;
        dst.pitchSemis = slices[(size_t)i].pitchSemis;
        dst.levelDb = slices[(size_t)i].levelDb;
        dst.reverse = slices[(size_t)i].reverse;
        dst.loop = slices[(size_t)i].loop;
        dst.chokeGroup = chokeGroup;
    }
    return writeKitProgramXpm(xpmPath, sampleBaseName, pads);
}

inline std::string unescapeProcMount(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '\\' && i + 3 < s.size()
            && s[i + 1] >= '0' && s[i + 1] <= '7'
            && s[i + 2] >= '0' && s[i + 2] <= '7'
            && s[i + 3] >= '0' && s[i + 3] <= '7')
        {
            int val = (s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0');
            out.push_back((char)val);
            i += 3;
        }
        else
        {
            out.push_back(s[i]);
        }
    }
    return out;
}

inline std::string toLowerAscii(std::string s)
{
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

struct ExportMounts
{
    std::vector<std::string> external;
    std::vector<std::string> internal;
};

// Only actual mounted filesystems qualify. A writable, empty mountpoint left on the
// system partition after removal is not a drive. No filesystem access in this parser.
inline ExportMounts parseExportMounts(const std::string& text)
{
    ExportMounts mounts;
    std::istringstream input(text);
    std::string line;
    std::vector<std::pair<std::string, std::string>> removable;
    std::vector<std::string> reservedDevices;
    while (std::getline(input, line))
    {
        std::istringstream row(line);
        std::string device, path, fs, options;
        if (!(row >> device >> path >> fs >> options)) continue;
        path = unescapeProcMount(path);
        const bool media = path.rfind("/media/", 0) == 0;
        const std::string leaf = media ? toLowerAscii(path.substr(7)) : "";
        if (media && (leaf.empty() || leaf == "." || leaf == ".." || leaf.find('/') != std::string::npos
            || std::any_of(leaf.begin(), leaf.end(), [](unsigned char c) { return c < 32 || c == 127; })))
            continue;

        const bool internal = path == "/nvme" || path == "/storage" || leaf == "az01-internal"
                           || leaf.rfind("az01-internal-sd", 0) == 0;
        const bool reserved = path == "/" || leaf.rfind("az01-internal", 0) == 0 || leaf.rfind("acvs-", 0) == 0;
        if (internal || reserved) reservedDevices.push_back(device);
        if (!internal && (!media || reserved)) continue;
        if (fs == "tmpfs" || fs == "devtmpfs" || fs == "sysfs" || fs == "proc" || fs == "devpts"
            || fs == "ramfs" || fs == "overlay" || fs == "squashfs") continue;
        const std::string flags = "," + options + ",";
        if (flags.find(",rw,") == std::string::npos || flags.find(",ro,") != std::string::npos) continue;
        if (internal)
        {
            mounts.internal.push_back(path);
            continue;
        }
        removable.emplace_back(device, path);
    }

    // Stable by device, independent of volume labels and kernel enumeration order.
    std::stable_sort(removable.begin(), removable.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    for (const auto& entry : removable)
        if (std::find(reservedDevices.begin(), reservedDevices.end(), entry.first) == reservedDevices.end())
            mounts.external.push_back(entry.second);
    auto priority = [](const std::string& root) { return root == "/nvme" ? 0 : root == "/storage" ? 1 : 2; };
    std::stable_sort(mounts.internal.begin(), mounts.internal.end(), [&](const auto& a, const auto& b) {
        return priority(a) < priority(b);
    });
    return mounts;
}

inline ExportMounts mountedExportDrives()
{
#if defined(__linux__) && !defined(BTS_OFFLINE_TEST)
    std::string text;
    if (mpc::readTextFile("/proc/mounts", text)) return parseExportMounts(text);
#endif
    return {};
}

inline bool writeWavHeader(std::FILE* f, size_t numFrames, uint32_t sampleRate)
{
    if (!f || !sampleRate || sampleRate > UINT32_MAX / 4 || numFrames > (UINT32_MAX - 36u) / 4) return false;
    const uint16_t numChannels = 2;
    const uint16_t bitsPerSample = 16;
    const uint16_t blockAlign = (uint16_t)(numChannels * (bitsPerSample / 8));
    const uint32_t byteRate = sampleRate * blockAlign;
    const uint32_t dataBytes = (uint32_t)(numFrames * blockAlign);
    const uint32_t riffSize = 36u + dataBytes;

    auto writeU16 = [&](uint16_t v) {
        uint8_t b[2] = { (uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF) };
        return std::fwrite(b, 1, 2, f) == 2;
    };
    auto writeU32 = [&](uint32_t v) {
        uint8_t b[4] = {
            (uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF),
            (uint8_t)((v >> 16) & 0xFF), (uint8_t)((v >> 24) & 0xFF)
        };
        return std::fwrite(b, 1, 4, f) == 4;
    };

    bool ok = true;
    ok &= (std::fwrite("RIFF", 1, 4, f) == 4);
    ok &= writeU32(riffSize);
    ok &= (std::fwrite("WAVE", 1, 4, f) == 4);
    ok &= (std::fwrite("fmt ", 1, 4, f) == 4);
    ok &= writeU32(16);
    ok &= writeU16(1);
    ok &= writeU16(numChannels);
    ok &= writeU32(sampleRate);
    ok &= writeU32(byteRate);
    ok &= writeU16(blockAlign);
    ok &= writeU16(bitsPerSample);
    ok &= (std::fwrite("data", 1, 4, f) == 4);
    ok &= writeU32(dataBytes);
    return ok;
}

inline const char* exportSubfolderForPreset(int pathPreset)
{
    switch (pathPreset)
    {
        case 1:  return "Samples";
        case 2:  return "Drum Kits";
        case 3:  return ""; // Drive root
        default: return "BT Sampler Exports";
    }
}

// The host display limit is measured in bytes, not Unicode characters.
inline std::string exportDisplayPrefix(const std::string& text, size_t bytes)
{
    if (text.size() <= bytes) return text;
    while (bytes && (text[bytes] & 0xc0) == 0x80) --bytes;
    return text.substr(0, bytes);
}

enum class ExportStorage { None, External, Internal, Plugin };

struct ExportDestination
{
    ExportStorage storage = ExportStorage::None;
    std::string root;
    std::string dir;

    std::string label() const
    {
        if (storage == ExportStorage::Internal) return "INTERNAL";
        if (storage == ExportStorage::Plugin) return "PLUGIN";
        if (storage != ExportStorage::External) return "NO DRIVE";
        std::string leaf = root.substr(root.rfind('/') + 1);
        for (char& c : leaf)
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        return leaf.empty() ? "EXT DRIVE" : exportDisplayPrefix(leaf, 14);
    }

    std::string savedStatus(bool requestedExternal, const std::string& what) const
    {
        if (storage == ExportStorage::Plugin)
            return requestedExternal ? "NO EXT: SAVED PLUGIN/EXPORTS" : "NO INT: SAVED PLUGIN/EXPORTS";
        if (requestedExternal && storage == ExportStorage::Internal) return "NO EXT DRIVE: SAVED INTERNAL";
        return exportDisplayPrefix("SAVED " + label() + ": " + what, 31);
    }
};

inline std::string formatHumanExportPath(const ExportDestination& destination, const std::string& fullDir)
{
    if (fullDir.empty() || destination.storage == ExportStorage::None) return {};
    if (destination.storage == ExportStorage::Plugin) return fullDir + "/";
    if (fullDir == destination.root) return destination.label() + " /";
    if (fullDir.rfind(destination.root + "/", 0) != 0) return fullDir + "/";
    return destination.label() + " / " + fullDir.substr(destination.root.size() + 1) + "/";
}

// Preview and export use the same selection rules. Preview never creates folders.
inline ExportDestination resolveExportDir(const ExportMounts& mounts, const std::string& pluginFolder,
                                          bool preferExternal, int pathPreset, bool create)
{
    auto tryRoot = [create](const std::string& root, const std::string& sub) -> std::string {
        if (root.empty() || root == "/" || !writableExportDir(root)) return {};
        if (sub.empty()) return root;
        const std::string path = root + "/" + sub;
        const bool usable = create ? ensureDir(path) : (writableExportDir(path) || exportPathFree(path));
        return usable ? path : std::string{};
    };
    const std::string sub = exportSubfolderForPreset(pathPreset);
    if (preferExternal)
    {
        for (const auto& root : mounts.external)
            if (auto dir = tryRoot(root, sub); !dir.empty())
                return { ExportStorage::External, root, dir };
    }
    for (const auto& root : mounts.internal)
        if (auto dir = tryRoot(root, sub); !dir.empty())
            return { ExportStorage::Internal, root, dir };
    if (auto dir = tryRoot(pluginFolder, "Exports"); !dir.empty())
        return { ExportStorage::Plugin, pluginFolder, dir };
    return {};
}

inline ExportDestination resolveExportDir(bool preferExternal, int pathPreset, bool create = true)
{
    return resolveExportDir(mountedExportDrives(), mpc::pluginFolder(), preferExternal, pathPreset, create);
}

inline std::string resolveKitExportDir(const std::string& baseExportDir, const std::string& kitName, bool useKitSubdir)
{
    if (baseExportDir.empty() || !validExportToken(kitName)) return {};
    if (!useKitSubdir) return baseExportDir;
    std::string sub = baseExportDir + "/" + kitName;
    return createExportDir(sub) && writableExportDir(sub) ? sub : std::string{};
}

// A loaded project contains absolute paths. Reuse only a flat kit or its exact child
// folder in the selected destination, never an arbitrary prefix or a recreated path.
inline bool canReuseKit(const std::string& baseDir, const std::string& dir, const std::string& name,
                        const std::array<KitPadSlot, 64>& pads)
{
    if (baseDir.empty() || !validExportToken(name) || (dir != baseDir && dir != baseDir + "/" + name)
        || !writableExportDir(dir) || !regularExportFile(dir + "/" + name + ".xpm")) return false;
    for (const auto& pad : pads)
        if (pad.active && (pad.endFrame <= pad.startFrame || !validExportToken(pad.sampleBaseName)
            || pad.wavFileName != pad.sampleBaseName + ".wav" || !regularExportFile(dir + "/" + pad.wavFileName)))
            return false;
    return true;
}

inline std::string pickUniqueKitName(const std::string& dir, const std::string& namePrefix, bool useKitSubdir)
{
    const std::string pref = namePrefix.empty() ? "bt" : namePrefix;
    if (dir.empty() || !validExportToken(pref) || pref.size() > 92) return {};
    for (int idx = 1; idx <= 999; ++idx)
    {
        char suffix[8];
        std::snprintf(suffix, sizeof(suffix), "_%03d", idx);
        const std::string base = dir + "/" + pref + suffix;
        if (exportPathFree(base + ".wav") && exportPathFree(base + ".xpm")
            && (!useKitSubdir || exportPathFree(base))) return pref + suffix;
    }
    return {};
}

inline std::FILE* openUniqueWav(const std::string& dir, const std::string& prefix,
                                std::string& baseName, std::string& wavName)
{
    baseName = pickUniqueKitName(dir, prefix, false);
    wavName = baseName.empty() ? "" : baseName + ".wav";
    if (baseName.empty()) return nullptr;
    return std::fopen((dir + "/" + wavName).c_str(), "wbx");
}

// Zero-copy streaming 2-chunk ring-buffer WAV writer (avoids 105 MB temporary RAM copy on Full export!).
inline std::string exportRingBufferWav(const std::string& dir, const int16_t* ringInterleaved, size_t ringCapFrames,
                                       uint64_t oldestAbs, size_t numFrames,
                                       uint32_t sampleRate, const std::string& namePrefix)
{
    if (!ringInterleaved || ringCapFrames == 0 || numFrames == 0) return {};
    if (numFrames > ringCapFrames) numFrames = ringCapFrames;

    std::string baseName, wavName;
    std::FILE* f = openUniqueWav(dir, namePrefix, baseName, wavName);
    if (!f) return {};

    bool ok = writeWavHeader(f, numFrames, sampleRate);
    if (ok)
    {
        const size_t startIdx = (size_t)(oldestAbs % (uint64_t)ringCapFrames);
        const size_t firstFrames = std::min(numFrames, ringCapFrames - startIdx);
        const size_t secondFrames = numFrames - firstFrames;
        if (firstFrames > 0)
            ok &= (std::fwrite(ringInterleaved + startIdx * 2, sizeof(int16_t), firstFrames * 2, f) == firstFrames * 2);
        if (ok && secondFrames > 0)
            ok &= (std::fwrite(ringInterleaved, sizeof(int16_t), secondFrames * 2, f) == secondFrames * 2);
    }
    return finishExportFile(f, dir + "/" + wavName, ok) ? baseName : std::string{};
}

// Writes a single WAV file directly into dir using a unique auto-incrementing name (_001.._999)
inline bool writeUniqueWavFile(const std::string& dir, const std::string& namePrefix,
                               const int16_t* interleaved, size_t numFrames, uint32_t sampleRate,
                               std::string& outBaseName, std::string& outWavFileName)
{
    if (dir.empty() || !interleaved || numFrames == 0) return false;
    std::FILE* f = openUniqueWav(dir, namePrefix, outBaseName, outWavFileName);
    if (!f) return false;
    bool ok = writeWavHeader(f, numFrames, sampleRate);
    if (ok)
    {
        size_t totalSamples = numFrames * 2;
        ok &= (std::fwrite(interleaved, sizeof(int16_t), totalSamples, f) == totalSamples);
    }
    return finishExportFile(f, dir + "/" + outWavFileName, ok);
}

// Writes a trimmed slice WAV with gentle 1.5 ms half-cosine de-click micro-fades at start & end
// so individual trimmed pads never click inside native MPC Drum Programs (zero large heap copy!).
inline bool writeTrimmedWavFile(const std::string& dir, const std::string& namePrefix,
                                const int16_t* interleaved, size_t numFrames, uint32_t sampleRate,
                                std::string& outBaseName, std::string& outWavFileName,
                                float declickMs = 1.5f)
{
    if (dir.empty() || !interleaved || numFrames == 0) return false;
    std::FILE* f = openUniqueWav(dir, namePrefix, outBaseName, outWavFileName);
    if (!f) return false;

    bool ok = writeWavHeader(f, numFrames, sampleRate);
    if (ok)
    {
        const size_t maxFade = (size_t)std::llround((double)declickMs * 0.001 * (double)std::max<uint32_t>(8000, sampleRate));
        const size_t fadeFrames = std::min<size_t>(256, std::min(maxFade, numFrames / 4));
        if (fadeFrames == 0)
        {
            size_t totalSamples = numFrames * 2;
            ok &= (std::fwrite(interleaved, sizeof(int16_t), totalSamples, f) == totalSamples);
        }
        else
        {
            int16_t edgeBuf[256 * 2];
            constexpr double kPi = 3.14159265358979323846;
            // Fade-in head
            for (size_t i = 0; i < fadeFrames; ++i)
            {
                double t = (double)i / (double)fadeFrames;
                double g = 0.5 - 0.5 * std::cos(kPi * t);
                edgeBuf[i * 2 + 0] = (int16_t)std::lrint((double)interleaved[i * 2 + 0] * g);
                edgeBuf[i * 2 + 1] = (int16_t)std::lrint((double)interleaved[i * 2 + 1] * g);
            }
            ok &= (std::fwrite(edgeBuf, sizeof(int16_t), fadeFrames * 2, f) == fadeFrames * 2);

            // Untouched middle body
            size_t midFrames = numFrames - fadeFrames * 2;
            if (ok && midFrames > 0)
                ok &= (std::fwrite(interleaved + fadeFrames * 2, sizeof(int16_t), midFrames * 2, f) == midFrames * 2);

            // Fade-out tail
            if (ok)
            {
                const size_t tailOff = numFrames - fadeFrames;
                for (size_t i = 0; i < fadeFrames; ++i)
                {
                    double t = (double)(i + 1) / (double)fadeFrames;
                    double g = 0.5 + 0.5 * std::cos(kPi * t);
                    edgeBuf[i * 2 + 0] = (int16_t)std::lrint((double)interleaved[(tailOff + i) * 2 + 0] * g);
                    edgeBuf[i * 2 + 1] = (int16_t)std::lrint((double)interleaved[(tailOff + i) * 2 + 1] * g);
                }
                ok &= (std::fwrite(edgeBuf, sizeof(int16_t), fadeFrames * 2, f) == fadeFrames * 2);
            }
        }
    }
    return finishExportFile(f, dir + "/" + outWavFileName, ok);
}

// Writes interleaved stereo int16 PCM samples as a 16-bit WAV (+ optional sliced .xpm Drum Program).
inline std::string exportWavAndXpm(const int16_t* interleaved, size_t numFrames,
                                   uint32_t sampleRate,
                                   const std::vector<ExportSlice>& slices,
                                   bool chokeGroup,
                                   bool preferExternal,
                                   const std::string& namePrefix,
                                   bool writeXpm,
                                   bool& outUsedExternal,
                                   std::string& outFullWavPath)
{
    outUsedExternal = false;
    outFullWavPath.clear();
    if (!interleaved || numFrames == 0) return {};

    const auto destination = resolveExportDir(preferExternal, 0);
    const auto& dir = destination.dir;
    std::string baseName, wavName;
    if (!writeUniqueWavFile(dir, namePrefix, interleaved, numFrames, sampleRate, baseName, wavName)) return {};

    // Emit matching sliced MPC Drum Program (.xpm) beside the WAV when exporting a sliced Grab
    if (writeXpm && !slices.empty()
        && !writeMpcDrumProgramXpm(dir + "/" + baseName + ".xpm", baseName, wavName, slices, chokeGroup)) return {};

    outUsedExternal = destination.storage == ExportStorage::External;
    outFullWavPath = dir + "/" + wavName;
    return baseName;
}

} // namespace bts

#endif // BT_SAMPLER_WAV_EXPORT_H
