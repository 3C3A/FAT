// FAT.cpp
//
// build: g++ -std=c++17 -O2 fat.cpp -o FAT.exe -static
//

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <winioctl.h>

#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <optional>
#include <array>
#include <unordered_set>
#include <chrono>
#include <cctype>
#include <limits>

using namespace std;

enum class FatType {
    Auto,
    FAT12,
    FAT16,
    FAT32
};

struct Geometry {
    FatType type = FatType::Auto;

    uint32_t bytesPerSector = 512;
    uint32_t sectorsPerCluster = 0;
    uint32_t reservedSectors = 1;
    uint32_t numFATs = 2;

    uint32_t rootEntries = 0;     // FAT12/16 only
    uint32_t rootCluster = 2;     // FAT32 only

    uint32_t totalSectors = 0;
    uint32_t fatSize16 = 0;       // FAT12/16
    uint32_t fatSize32 = 0;       // FAT32

    uint32_t rootDirSectors = 0;   // FAT12/16 only
    uint32_t firstDataSector = 0;
    uint32_t clusterCount = 0;
};

struct FileRecord {
    vector<array<uint8_t, 32>> rawEntries; // LFN + SFN raw entries
    vector<uint8_t> data;
    uint32_t size = 0;
    uint32_t firstCluster = 0;
};

static void usage() {
    cout << "Usage:\n";
    cout << "  FAT img <image file> <size in B> [-FAT12|-FAT16|-FAT32]\n";
    cout << "      Create a new disk image\n";
    cout << "\n";
    cout << "  FAT fmt <image file> [-FAT12|-FAT16|-FAT32]\n";
    cout << "      Rebuild filesystem structure only (data not preserved)\n";
    cout << "\n";
    cout << "  FAT conv <source image> <target image> [-FAT12|-FAT16|-FAT32]\n";
    cout << "      Convert filesystem and copy files (root-based copy)\n";
    cout << "\n";
    cout << "  FAT vol <disk Volume> [-FAT12|-FAT16|-FAT32]\n";
    cout << "      Volume rebuild + repair + defrag (no file deletion)\n";
    cout << "      - LFN reconstruction (when possible)\n";
    cout << "      - FAT chain repair (loop / broken chain fix)\n";
    cout << "      - Cluster defragmentation (logical reorder only)\n";
    cout << "      - Orphan cluster recovery (linked if possible)\n";
    cout << "\n";
    cout << "Examples:\n";
    cout << "  FAT img disk.img 16777216 -FAT16\n";
    cout << "  FAT img disk.img 67108864 -FAT32\n";
    cout << "  FAT img floppy.img 1474560 -FAT12\n";
    cout << "  FAT fmt disk.img -FAT16\n";
    cout << "  FAT conv disk.img new.img -FAT12\n";
    cout << "  FAT vol E: -FAT16\n";
}

static string upperCopy(string s) {
    for (char& ch : s) {
        ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
    }
    return s;
}

static string trimRightSpaces(string s) {
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

static string padRight(string s, size_t len, char pad = ' ') {
    if (s.size() > len) s.resize(len);
    if (s.size() < len) s.append(len - s.size(), pad);
    return s;
}

static bool parseU64(const string& text, uint64_t& out) {
    if (text.empty() || text[0] == '-') return false;
    try {
        size_t idx = 0;
        unsigned long long v = stoull(text, &idx, 10);
        if (idx != text.size()) return false;
        out = static_cast<uint64_t>(v);
        return true;
    } catch (...) {
        return false;
    }
}

static void w16(uint8_t* b, size_t off, uint16_t v) {
    b[off + 0] = static_cast<uint8_t>(v & 0xFF);
    b[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

static void w32(uint8_t* b, size_t off, uint32_t v) {
    b[off + 0] = static_cast<uint8_t>(v & 0xFF);
    b[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    b[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    b[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

static void w16(vector<uint8_t>& b, size_t off, uint16_t v) {
    w16(b.data(), off, v);
}

static void w32(vector<uint8_t>& b, size_t off, uint32_t v) {
    w32(b.data(), off, v);
}

static uint16_t r16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

static uint32_t r32(const uint8_t* p) {
    return static_cast<uint32_t>(
        static_cast<uint32_t>(p[0]) |
        (static_cast<uint32_t>(p[1]) << 8) |
        (static_cast<uint32_t>(p[2]) << 16) |
        (static_cast<uint32_t>(p[3]) << 24)
    );
}

static uint32_t ceilDivU32(uint32_t a, uint32_t b) {
    return (a + b - 1) / b;
}

static string fatTypeName(FatType t) {
    if (t == FatType::FAT12) return "FAT12";
    if (t == FatType::FAT16) return "FAT16";
    if (t == FatType::FAT32) return "FAT32";
    return "AUTO";
}

static uint32_t fatEoc(FatType t) {
    if (t == FatType::FAT12) return 0x0FFFu;
    if (t == FatType::FAT16) return 0xFFFFu;
    return 0x0FFFFFFFu;
}

static bool fatIsEoc(FatType t, uint32_t v) {
    if (t == FatType::FAT12) return v >= 0x0FF8u;
    if (t == FatType::FAT16) return v >= 0xFFF8u;
    return v >= 0x0FFFFFF8u;
}

static bool isFat12ClusterCount(uint32_t c) { return c >= 1 && c < 4085; }
static bool isFat16ClusterCount(uint32_t c) { return c >= 4085 && c < 65525; }
static bool isFat32ClusterCount(uint32_t c) { return c >= 65525; }

static bool isDeletedEntry(const uint8_t* e) { return e[0] == 0xE5; }
static bool isEndEntry(const uint8_t* e) { return e[0] == 0x00; }
static bool isLFNEntry(const uint8_t* e) { return e[11] == 0x0F; }
static bool isVolumeLabelEntry(const uint8_t* e) { return (e[11] & 0x08) != 0; }
static bool isDirectoryEntry(const uint8_t* e) { return (e[11] & 0x10) != 0; }

static uint32_t readStartCluster(const uint8_t* e, FatType type) {
    uint32_t low = r16(&e[26]);
    if (type == FatType::FAT32) {
        uint32_t high = r16(&e[20]);
        return low | (high << 16);
    }
    return low;
}

static bool readAtStream(istream& in, uint64_t off, void* buf, size_t sz) {
    in.seekg(static_cast<streamoff>(off), ios::beg);
    if (!in) return false;
    in.read(reinterpret_cast<char*>(buf), static_cast<streamsize>(sz));
    return static_cast<size_t>(in.gcount()) == sz;
}

static bool writeAtStream(ostream& out, uint64_t off, const void* buf, size_t sz) {
    out.seekp(static_cast<streamoff>(off), ios::beg);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(buf), static_cast<streamsize>(sz));
    return static_cast<bool>(out);
}

static bool readAtHandle(HANDLE h, uint64_t off, void* buf, DWORD sz) {
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(off);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    DWORD got = 0;
    return ReadFile(h, buf, sz, &got, nullptr) && got == sz;
}

static bool writeAtHandle(HANDLE h, uint64_t off, const void* buf, DWORD sz) {
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(off);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    DWORD put = 0;
    return WriteFile(h, buf, sz, &put, nullptr) && put == sz;
}

static uint32_t makeVolumeID() {
    uint64_t now = static_cast<uint64_t>(chrono::high_resolution_clock::now().time_since_epoch().count());
    return static_cast<uint32_t>((now >> 4) ^ (now & 0xFFFFFFFFu));
}

static optional<Geometry> buildGeometry(uint64_t totalBytes, FatType forcedType) {
    if (totalBytes < 512 || (totalBytes % 512) != 0) return nullopt;

    const uint32_t totalSectors = static_cast<uint32_t>(totalBytes / 512);

    auto build12_16 = [&](FatType type) -> optional<Geometry> {
        Geometry g;
        g.type = type;
        g.bytesPerSector = 512;
        g.reservedSectors = 1;
        g.numFATs = 2;
        g.rootEntries = (type == FatType::FAT12) ? 224 : 512;

        const vector<uint32_t> spcCandidates = (type == FatType::FAT12)
            ? vector<uint32_t>{1, 2, 4, 8}
            : vector<uint32_t>{1, 2, 4, 8, 16, 32, 64, 128};

        for (uint32_t spc : spcCandidates) {
            g.sectorsPerCluster = spc;
            g.rootDirSectors = ceilDivU32(g.rootEntries * 32u, g.bytesPerSector);

            uint32_t fatSize = 1;
            for (int it = 0; it < 64; ++it) {
                uint32_t usedBeforeData = g.reservedSectors + g.rootDirSectors + g.numFATs * fatSize;
                if (usedBeforeData >= totalSectors) break;

                uint32_t dataSectors = totalSectors - usedBeforeData;
                uint32_t clusterCount = dataSectors / g.sectorsPerCluster;
                if (clusterCount == 0) break;

                uint32_t fatEntries = clusterCount + 2;
                uint32_t fatBytes = (type == FatType::FAT12)
                    ? ((fatEntries * 3 + 1) / 2)
                    : (fatEntries * 2);

                uint32_t newFatSize = ceilDivU32(fatBytes, g.bytesPerSector);
                if (newFatSize == fatSize) {
                    g.totalSectors = totalSectors;
                    g.fatSize16 = fatSize;
                    g.fatSize32 = 0;
                    g.firstDataSector = g.reservedSectors + g.numFATs * g.fatSize16 + g.rootDirSectors;
                    if (g.firstDataSector >= totalSectors) break;
                    uint32_t finalDataSectors = totalSectors - g.firstDataSector;
                    g.clusterCount = finalDataSectors / g.sectorsPerCluster;
                    if ((type == FatType::FAT12 && isFat12ClusterCount(g.clusterCount)) ||
                        (type == FatType::FAT16 && isFat16ClusterCount(g.clusterCount))) {
                        g.type = type;
                        return g;
                    }
                    break;
                }
                fatSize = newFatSize;
            }
        }
        return nullopt;
    };

    auto build32 = [&]() -> optional<Geometry> {
        Geometry g;
        g.type = FatType::FAT32;
        g.bytesPerSector = 512;
        g.reservedSectors = 32;
        g.numFATs = 2;
        g.rootEntries = 0;
        g.rootCluster = 2;

        const vector<uint32_t> spcCandidates = {1, 2, 4, 8, 16, 32, 64, 128};

        for (uint32_t spc : spcCandidates) {
            g.sectorsPerCluster = spc;
            g.rootDirSectors = 0;

            uint32_t fatSize = 1;
            for (int it = 0; it < 64; ++it) {
                uint32_t usedBeforeData = g.reservedSectors + g.numFATs * fatSize;
                if (usedBeforeData >= totalSectors) break;

                uint32_t dataSectors = totalSectors - usedBeforeData;
                uint32_t clusterCount = dataSectors / g.sectorsPerCluster;
                if (clusterCount == 0) break;

                uint32_t fatEntries = clusterCount + 2;
                uint32_t fatBytes = fatEntries * 4;
                uint32_t newFatSize = ceilDivU32(fatBytes, g.bytesPerSector);

                if (newFatSize == fatSize) {
                    g.totalSectors = totalSectors;
                    g.fatSize16 = 0;
                    g.fatSize32 = fatSize;
                    g.firstDataSector = g.reservedSectors + g.numFATs * g.fatSize32;
                    if (g.firstDataSector >= totalSectors) break;
                    uint32_t finalDataSectors = totalSectors - g.firstDataSector;
                    g.clusterCount = finalDataSectors / g.sectorsPerCluster;
                    if (isFat32ClusterCount(g.clusterCount)) return g;
                    break;
                }
                fatSize = newFatSize;
            }
        }
        return nullopt;
    };

    if (forcedType == FatType::FAT12) return build12_16(FatType::FAT12);
    if (forcedType == FatType::FAT16) return build12_16(FatType::FAT16);
    if (forcedType == FatType::FAT32) return build32();

    if (auto g = build12_16(FatType::FAT12)) return g;
    if (auto g = build12_16(FatType::FAT16)) return g;
    return build32();
}

static vector<uint8_t> buildBootSector(const Geometry& g, const string& label, uint32_t volumeId) {
    vector<uint8_t> bs(512, 0);

    bs[0] = 0xEB;
    bs[1] = 0x3C;
    bs[2] = 0x90;

    const char oem[8] = {'M','Y','F','A','T',' ',' ',' '};
    memcpy(&bs[3], oem, 8);

    w16(bs, 11, static_cast<uint16_t>(g.bytesPerSector));
    bs[13] = static_cast<uint8_t>(g.sectorsPerCluster);
    w16(bs, 14, static_cast<uint16_t>(g.reservedSectors));
    bs[16] = static_cast<uint8_t>(g.numFATs);

    if (g.type == FatType::FAT32) {
        w16(bs, 17, 0);
        w16(bs, 19, 0);
        bs[21] = 0xF8;
        w16(bs, 22, 0);
        w16(bs, 24, 63);
        w16(bs, 26, 255);
        w32(bs, 28, 0);
        w32(bs, 32, g.totalSectors);
        w32(bs, 36, g.fatSize32);
        w16(bs, 40, 0);
        w16(bs, 42, 0);
        w32(bs, 44, g.rootCluster);
        w16(bs, 48, 1);
        w16(bs, 50, 6);

        bs[64] = 0x80;
        bs[66] = 0x29;
        w32(bs, 67, volumeId);

        string vol = padRight(upperCopy(label), 11, ' ');
        memcpy(&bs[71], vol.data(), 11);
        string fs = "FAT32   ";
        memcpy(&bs[82], fs.data(), 8);

        bs[510] = 0x55;
        bs[511] = 0xAA;
        return bs;
    }

    w16(bs, 17, static_cast<uint16_t>(g.rootEntries));
    if (g.totalSectors <= 0xFFFF) {
        w16(bs, 19, static_cast<uint16_t>(g.totalSectors));
        w32(bs, 32, 0);
    } else {
        w16(bs, 19, 0);
        w32(bs, 32, g.totalSectors);
    }
    bs[21] = 0xF8;
    w16(bs, 22, static_cast<uint16_t>(g.fatSize16));
    w16(bs, 24, 63);
    w16(bs, 26, 255);
    w32(bs, 28, 0);

    bs[36] = 0x80;
    bs[38] = 0x29;
    w32(bs, 39, volumeId);

    string vol = padRight(upperCopy(label), 11, ' ');
    memcpy(&bs[43], vol.data(), 11);
    string fs = (g.type == FatType::FAT12) ? "FAT12   " : "FAT16   ";
    memcpy(&bs[54], fs.data(), 8);

    bs[510] = 0x55;
    bs[511] = 0xAA;
    return bs;
}

static vector<uint8_t> buildFSInfo() {
    vector<uint8_t> fs(512, 0);
    w32(fs, 0, 0x41615252);
    w32(fs, 484, 0x61417272);
    w32(fs, 488, 0xFFFFFFFFu);
    w32(fs, 492, 0xFFFFFFFFu);
    fs[510] = 0x55;
    fs[511] = 0xAA;
    return fs;
}

static vector<uint8_t> buildInitialFAT(const Geometry& g) {
    size_t fatBytes = (g.type == FatType::FAT32)
        ? static_cast<size_t>(g.fatSize32) * g.bytesPerSector
        : static_cast<size_t>(g.fatSize16) * g.bytesPerSector;

    vector<uint8_t> fat(fatBytes, 0);

    if (g.type == FatType::FAT12) {
        fat[0] = 0xF8;
        fat[1] = 0xFF;
        fat[2] = 0xFF;
    } else if (g.type == FatType::FAT16) {
        fat[0] = 0xF8;
        fat[1] = 0xFF;
        fat[2] = 0xFF;
        fat[3] = 0xFF;
    } else {
        fat[0] = 0xF8;
        fat[1] = 0xFF;
        fat[2] = 0xFF;
        fat[3] = 0x0F;
        fat[4] = 0xFF;
        fat[5] = 0xFF;
        fat[6] = 0xFF;
        fat[7] = 0x0F;
    }

    return fat;
}

static uint32_t getFATEntry(const vector<uint8_t>& fat, FatType t, uint32_t cluster) {
    if (t == FatType::FAT12) {
        size_t off = static_cast<size_t>(cluster + cluster / 2);
        if (off + 1 >= fat.size()) return 0x0FFFu;
        if ((cluster & 1u) == 0) {
            return static_cast<uint32_t>(fat[off] | ((fat[off + 1] & 0x0F) << 8));
        }
        return static_cast<uint32_t>(((fat[off] >> 4) | (fat[off + 1] << 4)) & 0x0FFFu);
    }

    if (t == FatType::FAT16) {
        size_t off = static_cast<size_t>(cluster) * 2u;
        if (off + 1 >= fat.size()) return 0xFFFFu;
        return r16(&fat[off]);
    }

    size_t off = static_cast<size_t>(cluster) * 4u;
    if (off + 3 >= fat.size()) return 0x0FFFFFFFu;
    return r32(&fat[off]) & 0x0FFFFFFFu;
}

static void setFATEntry(vector<uint8_t>& fat, FatType t, uint32_t cluster, uint32_t value) {
    if (t == FatType::FAT12) {
        size_t off = static_cast<size_t>(cluster + cluster / 2);
        if (off + 1 >= fat.size()) return;
        uint16_t v = static_cast<uint16_t>(value & 0x0FFFu);
        if ((cluster & 1u) == 0) {
            fat[off] = static_cast<uint8_t>(v & 0xFF);
            fat[off + 1] = static_cast<uint8_t>((fat[off + 1] & 0xF0) | ((v >> 8) & 0x0F));
        } else {
            fat[off] = static_cast<uint8_t>((fat[off] & 0x0F) | ((v << 4) & 0xF0));
            fat[off + 1] = static_cast<uint8_t>((v >> 4) & 0xFF);
        }
    } else if (t == FatType::FAT16) {
        size_t off = static_cast<size_t>(cluster) * 2u;
        if (off + 1 >= fat.size()) return;
        w16(fat, off, static_cast<uint16_t>(value & 0xFFFFu));
    } else {
        size_t off = static_cast<size_t>(cluster) * 4u;
        if (off + 3 >= fat.size()) return;
        w32(fat, off, value & 0x0FFFFFFFu);
    }
}

static void reserveClusterChain(vector<uint8_t>& fat, FatType t, uint32_t startCluster, uint32_t count) {
    if (count == 0) return;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t cur = startCluster + i;
        uint32_t next = (i + 1 < count) ? (cur + 1) : fatEoc(t);
        setFATEntry(fat, t, cur, next);
    }
}

static bool isClusterValid(const Geometry& g, uint32_t cluster) {
    return cluster >= 2 && cluster < g.clusterCount + 2;
}

static vector<uint32_t> getClusterChainSafe(const Geometry& g, const vector<uint8_t>& fat, uint32_t startCluster) {
    vector<uint32_t> chain;
    unordered_set<uint32_t> seen;
    uint32_t c = startCluster;

    while (isClusterValid(g, c)) {
        if (seen.count(c)) break;
        seen.insert(c);
        chain.push_back(c);

        uint32_t next = getFATEntry(fat, g.type, c);
        if (fatIsEoc(g.type, next)) break;
        if (!isClusterValid(g, next)) break;
        c = next;
    }

    return chain;
}

static vector<uint8_t> readClusterChainBytes(istream& src, const Geometry& g, const vector<uint8_t>& fat, uint32_t firstCluster) {
    vector<uint8_t> data;
    if (firstCluster < 2) return data;

    auto chain = getClusterChainSafe(g, fat, firstCluster);
    const uint32_t clusterBytes = g.bytesPerSector * g.sectorsPerCluster;
    const uint64_t dataOffset = static_cast<uint64_t>(g.firstDataSector) * g.bytesPerSector;

    for (uint32_t c : chain) {
        vector<uint8_t> buf(clusterBytes, 0);
        uint64_t off = dataOffset + static_cast<uint64_t>(c - 2) * clusterBytes;
        readAtStream(src, off, buf.data(), buf.size());
        data.insert(data.end(), buf.begin(), buf.end());
    }

    return data;
}

static vector<uint8_t> readRootDirectoryBytes(istream& src, const Geometry& g, const vector<uint8_t>& fat) {
    if (g.type == FatType::FAT32) {
        return readClusterChainBytes(src, g, fat, g.rootCluster);
    }

    size_t bytes = static_cast<size_t>(g.rootDirSectors) * g.bytesPerSector;
    vector<uint8_t> root(bytes, 0);
    uint64_t rootOff = static_cast<uint64_t>(g.reservedSectors + g.numFATs * g.fatSize16) * g.bytesPerSector;
    readAtStream(src, rootOff, root.data(), root.size());
    return root;
}

static vector<uint8_t> readFileDataFromChain(istream& src, const Geometry& g, const vector<uint8_t>& fat, uint32_t firstCluster, uint32_t fileSize) {
    vector<uint8_t> data;
    data.reserve(fileSize);

    if (fileSize == 0) return data;
    if (firstCluster < 2) {
        data.resize(fileSize, 0);
        return data;
    }

    auto chain = getClusterChainSafe(g, fat, firstCluster);
    const uint32_t clusterBytes = g.bytesPerSector * g.sectorsPerCluster;
    const uint64_t dataOffset = static_cast<uint64_t>(g.firstDataSector) * g.bytesPerSector;

    for (uint32_t c : chain) {
        vector<uint8_t> buf(clusterBytes, 0);
        uint64_t off = dataOffset + static_cast<uint64_t>(c - 2) * clusterBytes;
        readAtStream(src, off, buf.data(), buf.size());

        size_t take = min<size_t>(buf.size(), fileSize - data.size());
        data.insert(data.end(), buf.begin(), buf.begin() + take);
        if (data.size() >= fileSize) break;
    }

    if (data.size() < fileSize) data.resize(fileSize, 0);
    return data;
}

static string decodeVolumeLabel(const uint8_t* e) {
    string s(reinterpret_cast<const char*>(e), 11);
    return trimRightSpaces(s);
}

static optional<Geometry> parseBootFromBytes(const uint8_t bs[512]) {
    if (bs[510] != 0x55 || bs[511] != 0xAA) return nullopt;

    Geometry g;
    g.bytesPerSector = r16(&bs[11]);
    g.sectorsPerCluster = bs[13];
    g.reservedSectors = r16(&bs[14]);
    g.numFATs = bs[16];
    g.rootEntries = r16(&bs[17]);

    uint16_t total16 = r16(&bs[19]);
    uint32_t total32 = r32(&bs[32]);
    g.totalSectors = total16 ? total16 : total32;

    uint16_t fat16 = r16(&bs[22]);
    uint32_t fat32 = r32(&bs[36]);

    if (fat32 != 0 && g.rootEntries == 0) {
        g.type = FatType::FAT32;
        g.fatSize16 = 0;
        g.fatSize32 = fat32;
        g.rootCluster = r32(&bs[44]);
        g.rootDirSectors = 0;
        g.firstDataSector = g.reservedSectors + g.numFATs * g.fatSize32;
        if (g.totalSectors < g.firstDataSector) return nullopt;
        g.clusterCount = (g.totalSectors - g.firstDataSector) / g.sectorsPerCluster;
        if (!isFat32ClusterCount(g.clusterCount)) return nullopt;
        return g;
    }

    if (fat16 == 0) return nullopt;

    g.fatSize16 = fat16;
    g.fatSize32 = 0;
    g.rootDirSectors = ceilDivU32(g.rootEntries * 32u, g.bytesPerSector);
    g.firstDataSector = g.reservedSectors + g.numFATs * g.fatSize16 + g.rootDirSectors;
    if (g.totalSectors < g.firstDataSector) return nullopt;
    g.clusterCount = (g.totalSectors - g.firstDataSector) / g.sectorsPerCluster;

    if (isFat12ClusterCount(g.clusterCount)) g.type = FatType::FAT12;
    else if (isFat16ClusterCount(g.clusterCount)) g.type = FatType::FAT16;
    else return nullopt;

    return g;
}

static optional<Geometry> parseBootFromStream(istream& in) {
    uint8_t bs[512];
    if (!readAtStream(in, 0, bs, sizeof(bs))) return nullopt;
    return parseBootFromBytes(bs);
}

static optional<Geometry> parseBootFromHandle(HANDLE h) {
    uint8_t bs[512];
    if (!readAtHandle(h, 0, bs, sizeof(bs))) return nullopt;
    return parseBootFromBytes(bs);
}

static bool prepareFileSize(ofstream& out, uint64_t totalBytes) {
    if (totalBytes == 0) return false;
    out.seekp(static_cast<streamoff>(totalBytes - 1), ios::beg);
    if (!out) return false;
    char zero = 0;
    out.write(&zero, 1);
    return static_cast<bool>(out);
}

static bool writeTargetRootAndFiles(
    ostream& out,
    const Geometry& g,
    const string& volumeLabel,
    const vector<FileRecord>& files,
    vector<uint8_t>& fat,
    uint32_t& nextCluster
) {
    const uint32_t clusterBytes = g.bytesPerSector * g.sectorsPerCluster;
    const uint64_t dataOffset = static_cast<uint64_t>(g.firstDataSector) * g.bytesPerSector;

    size_t requiredEntries = 1;
    for (const auto& f : files) requiredEntries += f.rawEntries.size();

    size_t rootSlots = 0;
    size_t rootBytes = 0;
    uint32_t rootClusters = 0;

    if (g.type == FatType::FAT32) {
        rootClusters = max<uint32_t>(1, ceilDivU32(static_cast<uint32_t>(requiredEntries * 32), clusterBytes));
        rootSlots = static_cast<size_t>(rootClusters) * clusterBytes / 32;
        rootBytes = static_cast<size_t>(rootClusters) * clusterBytes;

        reserveClusterChain(fat, g.type, g.rootCluster, rootClusters);
        nextCluster = g.rootCluster + rootClusters;
    } else {
        rootSlots = g.rootEntries;
        rootBytes = static_cast<size_t>(g.rootDirSectors) * g.bytesPerSector;
        nextCluster = 2;
    }

    if (requiredEntries > rootSlots) {
        cerr << "Root directory is full.\n";
        return false;
    }

    vector<uint8_t> root(rootBytes, 0);

    vector<uint8_t> labelEntry(32, 0);
    {
        string label = padRight(upperCopy(volumeLabel), 11, ' ');
        memcpy(labelEntry.data(), label.data(), 11);
        labelEntry[11] = 0x08;
    }
    memcpy(root.data(), labelEntry.data(), 32);

    size_t rootIndex = 1;

    for (const auto& recIn : files) {
        FileRecord rec = recIn;

        if (rootIndex + rec.rawEntries.size() > rootSlots) {
            cerr << "Root directory is full.\n";
            return false;
        }

        uint32_t startCluster = 0;
        if (rec.size > 0) {
            uint32_t clustersNeeded = ceilDivU32(rec.size, clusterBytes);
            startCluster = nextCluster;

            if (nextCluster + clustersNeeded - 1 >= g.clusterCount + 2) {
                cerr << "Not enough clusters in target image.\n";
                return false;
            }

            size_t srcPos = 0;
            for (uint32_t i = 0; i < clustersNeeded; ++i) {
                uint32_t cur = nextCluster++;
                uint32_t nxt = (i + 1 < clustersNeeded) ? (cur + 1) : fatEoc(g.type);
                setFATEntry(fat, g.type, cur, nxt);

                vector<uint8_t> clusterBuf(clusterBytes, 0);
                size_t take = min<size_t>(clusterBytes, rec.data.size() - srcPos);
                if (take > 0) {
                    memcpy(clusterBuf.data(), rec.data.data() + srcPos, take);
                    srcPos += take;
                }

                uint64_t off = dataOffset + static_cast<uint64_t>(cur - 2) * clusterBytes;
                if (!writeAtStream(out, off, clusterBuf.data(), clusterBuf.size())) {
                    cerr << "Failed to write file data.\n";
                    return false;
                }
            }
        }

        if (!rec.rawEntries.empty()) {
            auto& shortEntry = rec.rawEntries.back();
            w16(shortEntry.data(), 26, static_cast<uint16_t>(startCluster & 0xFFFFu));
            if (g.type == FatType::FAT32) {
                w16(shortEntry.data(), 20, static_cast<uint16_t>((startCluster >> 16) & 0xFFFFu));
            }
            w32(shortEntry.data(), 28, rec.size);
        }

        for (size_t i = 0; i < rec.rawEntries.size(); ++i) {
            memcpy(root.data() + (rootIndex * 32), rec.rawEntries[i].data(), 32);
            ++rootIndex;
        }
    }

    if (g.type == FatType::FAT32) {
        for (uint32_t i = 0; i < rootClusters; ++i) {
            uint64_t off = dataOffset + static_cast<uint64_t>((g.rootCluster + i) - 2) * clusterBytes;
            if (!writeAtStream(out, off, root.data() + (static_cast<size_t>(i) * clusterBytes), clusterBytes)) {
                cerr << "Failed to write root directory.\n";
                return false;
            }
        }
    } else {
        uint64_t rootOff = static_cast<uint64_t>(g.reservedSectors + g.numFATs * g.fatSize16) * g.bytesPerSector;
        if (!writeAtStream(out, rootOff, root.data(), root.size())) {
            cerr << "Failed to write root directory.\n";
            return false;
        }
    }

    return true;
}

static bool writeTargetRootAndFilesHandle(
    HANDLE h,
    const Geometry& g,
    const string& volumeLabel,
    const vector<FileRecord>& files,
    vector<uint8_t>& fat,
    uint32_t& nextCluster
) {
    const uint32_t clusterBytes = g.bytesPerSector * g.sectorsPerCluster;
    const uint64_t dataOffset = static_cast<uint64_t>(g.firstDataSector) * g.bytesPerSector;

    size_t requiredEntries = 1;
    for (const auto& f : files) requiredEntries += f.rawEntries.size();

    size_t rootSlots = 0;
    size_t rootBytes = 0;
    uint32_t rootClusters = 0;

    if (g.type == FatType::FAT32) {
        rootClusters = max<uint32_t>(1, ceilDivU32(static_cast<uint32_t>(requiredEntries * 32), clusterBytes));
        rootSlots = static_cast<size_t>(rootClusters) * clusterBytes / 32;
        rootBytes = static_cast<size_t>(rootClusters) * clusterBytes;

        reserveClusterChain(fat, g.type, g.rootCluster, rootClusters);
        nextCluster = g.rootCluster + rootClusters;
    } else {
        rootSlots = g.rootEntries;
        rootBytes = static_cast<size_t>(g.rootDirSectors) * g.bytesPerSector;
        nextCluster = 2;
    }

    if (requiredEntries > rootSlots) {
        cerr << "Root directory is full.\n";
        return false;
    }

    vector<uint8_t> root(rootBytes, 0);

    vector<uint8_t> labelEntry(32, 0);
    {
        string label = padRight(upperCopy(volumeLabel), 11, ' ');
        memcpy(labelEntry.data(), label.data(), 11);
        labelEntry[11] = 0x08;
    }
    memcpy(root.data(), labelEntry.data(), 32);

    size_t rootIndex = 1;

    for (const auto& recIn : files) {
        FileRecord rec = recIn;

        if (rootIndex + rec.rawEntries.size() > rootSlots) {
            cerr << "Root directory is full.\n";
            return false;
        }

        uint32_t startCluster = 0;
        if (rec.size > 0) {
            uint32_t clustersNeeded = ceilDivU32(rec.size, clusterBytes);
            startCluster = nextCluster;

            if (nextCluster + clustersNeeded - 1 >= g.clusterCount + 2) {
                cerr << "Not enough clusters in target volume.\n";
                return false;
            }

            size_t srcPos = 0;
            for (uint32_t i = 0; i < clustersNeeded; ++i) {
                uint32_t cur = nextCluster++;
                uint32_t nxt = (i + 1 < clustersNeeded) ? (cur + 1) : fatEoc(g.type);
                setFATEntry(fat, g.type, cur, nxt);

                vector<uint8_t> clusterBuf(clusterBytes, 0);
                size_t take = min<size_t>(clusterBytes, rec.data.size() - srcPos);
                if (take > 0) {
                    memcpy(clusterBuf.data(), rec.data.data() + srcPos, take);
                    srcPos += take;
                }

                uint64_t off = dataOffset + static_cast<uint64_t>(cur - 2) * clusterBytes;
                if (!writeAtHandle(h, off, clusterBuf.data(), static_cast<DWORD>(clusterBuf.size()))) {
                    cerr << "Failed to write file data.\n";
                    return false;
                }
            }
        }

        if (!rec.rawEntries.empty()) {
            auto& shortEntry = rec.rawEntries.back();
            w16(shortEntry.data(), 26, static_cast<uint16_t>(startCluster & 0xFFFFu));
            if (g.type == FatType::FAT32) {
                w16(shortEntry.data(), 20, static_cast<uint16_t>((startCluster >> 16) & 0xFFFFu));
            }
            w32(shortEntry.data(), 28, rec.size);
        }

        for (size_t i = 0; i < rec.rawEntries.size(); ++i) {
            memcpy(root.data() + (rootIndex * 32), rec.rawEntries[i].data(), 32);
            ++rootIndex;
        }
    }

    if (g.type == FatType::FAT32) {
        for (uint32_t i = 0; i < rootClusters; ++i) {
            uint64_t off = dataOffset + static_cast<uint64_t>((g.rootCluster + i) - 2) * clusterBytes;
            if (!writeAtHandle(h, off, root.data() + (static_cast<size_t>(i) * clusterBytes), static_cast<DWORD>(clusterBytes))) {
                cerr << "Failed to write root directory.\n";
                return false;
            }
        }
    } else {
        uint64_t rootOff = static_cast<uint64_t>(g.reservedSectors + g.numFATs * g.fatSize16) * g.bytesPerSector;
        if (!writeAtHandle(h, rootOff, root.data(), static_cast<DWORD>(root.size()))) {
            cerr << "Failed to write root directory.\n";
            return false;
        }
    }

    return true;
}

static bool writeImageFile(const string& filename, uint64_t sizeBytes, FatType forcedType, const vector<FileRecord>& files, const string& volumeLabel) {
    auto geomOpt = buildGeometry(sizeBytes, forcedType);
    if (!geomOpt.has_value()) {
        cerr << "Unable to build a valid FAT layout for this size.\n";
        return false;
    }

    Geometry g = geomOpt.value();
    ofstream out(filename, ios::binary | ios::trunc);
    if (!out) {
        cerr << "Failed to open output file: " << filename << "\n";
        return false;
    }

    if (!prepareFileSize(out, g.totalSectors * static_cast<uint64_t>(g.bytesPerSector))) {
        cerr << "Failed to set image size.\n";
        return false;
    }

    vector<uint8_t> boot = buildBootSector(g, volumeLabel, makeVolumeID());
    vector<uint8_t> fat = buildInitialFAT(g);

    uint32_t nextCluster = 2;
    if (g.type == FatType::FAT32) {
        reserveClusterChain(fat, g.type, g.rootCluster, 1);
        nextCluster = g.rootCluster + 1;
    }

    if (!writeTargetRootAndFiles(out, g, volumeLabel, files, fat, nextCluster)) {
        return false;
    }

    if (!writeAtStream(out, 0, boot.data(), boot.size())) {
        cerr << "Failed to write boot sector.\n";
        return false;
    }

    uint64_t fatBytes = fat.size();
    uint64_t fatOff1 = static_cast<uint64_t>(g.reservedSectors) * g.bytesPerSector;
    uint64_t fatOff2 = fatOff1 + fatBytes;

    if (!writeAtStream(out, fatOff1, fat.data(), fat.size())) {
        cerr << "Failed to write FAT #1.\n";
        return false;
    }
    if (!writeAtStream(out, fatOff2, fat.data(), fat.size())) {
        cerr << "Failed to write FAT #2.\n";
        return false;
    }

    if (g.type == FatType::FAT32) {
        vector<uint8_t> fsinfo = buildFSInfo();
        if (!writeAtStream(out, static_cast<uint64_t>(g.reservedSectors + 1) * g.bytesPerSector, fsinfo.data(), fsinfo.size())) {
            cerr << "Failed to write FSInfo.\n";
            return false;
        }
        if (!writeAtStream(out, static_cast<uint64_t>(6) * g.bytesPerSector, boot.data(), boot.size())) {
            cerr << "Failed to write backup boot sector.\n";
            return false;
        }
    }

    out.flush();

    cout << "Done.\n";
    cout << "File: " << filename << "\n";
    cout << "Type: " << fatTypeName(g.type) << "\n";
    cout << "Size: " << sizeBytes << " B\n";
    cout << "Total sectors: " << g.totalSectors << "\n";
    cout << "Sectors per cluster: " << g.sectorsPerCluster << "\n";
    cout << "FAT size: " << ((g.type == FatType::FAT32) ? g.fatSize32 : g.fatSize16) << " sectors\n";

    return true;
}

static bool collectRootFiles(istream& src, const Geometry& g, const vector<uint8_t>& fat, vector<FileRecord>& files, string& volumeLabel) {
    vector<uint8_t> root = readRootDirectoryBytes(src, g, fat);

    bool sawLabel = false;
    vector<array<uint8_t, 32>> lfnStack;

    for (size_t off = 0; off + 32 <= root.size(); off += 32) {
        const uint8_t* e = &root[off];

        if (isEndEntry(e)) break;
        if (isDeletedEntry(e)) {
            lfnStack.clear();
            continue;
        }

        if (isLFNEntry(e)) {
            array<uint8_t, 32> tmp{};
            memcpy(tmp.data(), e, 32);
            lfnStack.push_back(tmp);
            continue;
        }

        if (isVolumeLabelEntry(e)) {
            if (!sawLabel) {
                string label = decodeVolumeLabel(e);
                if (!label.empty()) volumeLabel = label;
                sawLabel = true;
            }
            lfnStack.clear();
            continue;
        }

        if (isDirectoryEntry(e)) {
            lfnStack.clear();
            continue;
        }

        FileRecord rec;

        reverse(lfnStack.begin(), lfnStack.end());
        for (auto& l : lfnStack) rec.rawEntries.push_back(l);
        lfnStack.clear();

        array<uint8_t, 32> shortEntry{};
        memcpy(shortEntry.data(), e, 32);
        rec.rawEntries.push_back(shortEntry);

        rec.size = r32(&e[28]);
        rec.firstCluster = readStartCluster(e, g.type);

        if (rec.size > 0 && rec.firstCluster >= 2) {
            rec.data = readFileDataFromChain(src, g, fat, rec.firstCluster, rec.size);
        }

        files.push_back(std::move(rec));
    }

    return true;
}

static bool convertImageFile(const string& sourceName, const string& targetName, FatType forcedTargetType) {
    fstream src(sourceName, ios::in | ios::binary);
    if (!src) {
        cerr << "Failed to open source image.\n";
        return false;
    }

    src.seekg(0, ios::end);
    streampos endPos = src.tellg();
    if (endPos == streampos(-1)) {
        cerr << "Failed to read source size.\n";
        return false;
    }

    uint64_t sizeBytes = static_cast<uint64_t>(endPos);
    src.seekg(0, ios::beg);

    auto srcGeomOpt = parseBootFromStream(src);
    if (!srcGeomOpt.has_value()) {
        cerr << "Failed to parse source boot sector.\n";
        return false;
    }

    Geometry srcGeom = srcGeomOpt.value();

    size_t srcFatBytes = static_cast<size_t>((srcGeom.type == FatType::FAT32) ? srcGeom.fatSize32 : srcGeom.fatSize16) * srcGeom.bytesPerSector;
    vector<uint8_t> srcFat(srcFatBytes, 0);

    uint64_t srcFatOff = static_cast<uint64_t>(srcGeom.reservedSectors) * srcGeom.bytesPerSector;
    if (!readAtStream(src, srcFatOff, srcFat.data(), srcFat.size())) {
        cerr << "Failed to read source FAT.\n";
        return false;
    }

    string volumeLabel = "NO NAME";
    vector<FileRecord> files;
    if (!collectRootFiles(src, srcGeom, srcFat, files, volumeLabel)) {
        return false;
    }

    FatType targetType = (forcedTargetType == FatType::Auto) ? srcGeom.type : forcedTargetType;
    if (!writeImageFile(targetName, sizeBytes, targetType, files, volumeLabel)) {
        return false;
    }

    cout << "Conversion complete.\n";
    cout << "Source: " << sourceName << "\n";
    cout << "Target: " << targetName << "\n";
    cout << "Target type: " << fatTypeName(targetType) << "\n";
    cout << "Preserved root files: " << files.size() << "\n";
    return true;
}

static bool parseTypeFlags(const vector<string>& args, FatType& forcedType, vector<string>& filtered, bool& hasFlag) {
    bool has12 = false, has16 = false, has32 = false;
    hasFlag = false;

    for (const auto& a : args) {
        if (a == "-FAT12") {
            has12 = true;
            hasFlag = true;
        } else if (a == "-FAT16") {
            has16 = true;
            hasFlag = true;
        } else if (a == "-FAT32") {
            has32 = true;
            hasFlag = true;
        } else {
            filtered.push_back(a);
        }
    }

    if ((has12 + has16 + has32) > 1) {
        cerr << "Cannot use multiple FAT type flags at once.\n";
        return false;
    }

    if (has12) forcedType = FatType::FAT12;
    else if (has16) forcedType = FatType::FAT16;
    else if (has32) forcedType = FatType::FAT32;
    else forcedType = FatType::Auto;

    return true;
}

static bool normalizeDrive(string& drive) {
    drive = upperCopy(drive);
    if (drive.size() == 1 && isalpha(static_cast<unsigned char>(drive[0]))) {
        drive.push_back(':');
        return true;
    }
    if (drive.size() == 2 && isalpha(static_cast<unsigned char>(drive[0])) && drive[1] == ':') {
        return true;
    }
    return false;
}

static HANDLE openVolume(const string& drive) {
    string path = "\\\\.\\" + drive;
    return CreateFileA(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr
    );
}

static bool lockAndDismountVolume(HANDLE h) {
    DWORD bytes = 0;
    if (!DeviceIoControl(h, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr)) return false;
    if (!DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr)) return false;
    return true;
}

static void unlockVolume(HANDLE h) {
    DWORD bytes = 0;
    DeviceIoControl(h, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr);
}

static bool getVolumeLength(HANDLE h, uint64_t& length) {
    GET_LENGTH_INFORMATION info{};
    DWORD bytes = 0;
    if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &info, sizeof(info), &bytes, nullptr)) {
        return false;
    }
    length = static_cast<uint64_t>(info.Length.QuadPart);
    return true;
}

static bool parseBootFromBytes(const uint8_t bs[512], Geometry& g) {
    if (bs[510] != 0x55 || bs[511] != 0xAA) return false;

    g.bytesPerSector = r16(&bs[11]);
    g.sectorsPerCluster = bs[13];
    g.reservedSectors = r16(&bs[14]);
    g.numFATs = bs[16];
    g.rootEntries = r16(&bs[17]);

    uint16_t total16 = r16(&bs[19]);
    uint32_t total32 = r32(&bs[32]);
    g.totalSectors = total16 ? total16 : total32;

    uint16_t fat16 = r16(&bs[22]);
    uint32_t fat32 = r32(&bs[36]);

    if (fat32 != 0 && g.rootEntries == 0) {
        g.type = FatType::FAT32;
        g.fatSize16 = 0;
        g.fatSize32 = fat32;
        g.rootCluster = r32(&bs[44]);
        g.rootDirSectors = 0;
        g.firstDataSector = g.reservedSectors + g.numFATs * g.fatSize32;
        if (g.totalSectors < g.firstDataSector) return false;
        g.clusterCount = (g.totalSectors - g.firstDataSector) / g.sectorsPerCluster;
        return isFat32ClusterCount(g.clusterCount);
    }

    if (fat16 == 0) return false;

    g.fatSize16 = fat16;
    g.fatSize32 = 0;
    g.rootDirSectors = ceilDivU32(g.rootEntries * 32u, g.bytesPerSector);
    g.firstDataSector = g.reservedSectors + g.numFATs * g.fatSize16 + g.rootDirSectors;
    if (g.totalSectors < g.firstDataSector) return false;
    g.clusterCount = (g.totalSectors - g.firstDataSector) / g.sectorsPerCluster;

    if (isFat12ClusterCount(g.clusterCount)) g.type = FatType::FAT12;
    else if (isFat16ClusterCount(g.clusterCount)) g.type = FatType::FAT16;
    else return false;

    return true;
}

static bool writeImageStructureOnly(const string& filename, uint64_t sizeBytes, FatType forcedType) {
    auto geomOpt = buildGeometry(sizeBytes, forcedType);
    if (!geomOpt.has_value()) {
        cerr << "Unable to build a valid FAT layout for this size.\n";
        return false;
    }

    Geometry g = geomOpt.value();
    ofstream out(filename, ios::binary | ios::trunc);
    if (!out) {
        cerr << "Failed to open output file: " << filename << "\n";
        return false;
    }

    if (!prepareFileSize(out, g.totalSectors * static_cast<uint64_t>(g.bytesPerSector))) {
        cerr << "Failed to set image size.\n";
        return false;
    }

    vector<uint8_t> boot = buildBootSector(g, "NO NAME", makeVolumeID());
    vector<uint8_t> fat = buildInitialFAT(g);

    if (g.type == FatType::FAT32) {
        reserveClusterChain(fat, g.type, g.rootCluster, 1);
    }

    vector<FileRecord> emptyFiles;
    uint32_t nextCluster = (g.type == FatType::FAT32) ? (g.rootCluster + 1) : 2;
    if (!writeTargetRootAndFiles(out, g, "NO NAME", emptyFiles, fat, nextCluster)) {
        return false;
    }

    if (!writeAtStream(out, 0, boot.data(), boot.size())) {
        cerr << "Failed to write boot sector.\n";
        return false;
    }

    uint64_t fatBytes = fat.size();
    uint64_t fatOff1 = static_cast<uint64_t>(g.reservedSectors) * g.bytesPerSector;
    uint64_t fatOff2 = fatOff1 + fatBytes;

    if (!writeAtStream(out, fatOff1, fat.data(), fat.size())) {
        cerr << "Failed to write FAT #1.\n";
        return false;
    }
    if (!writeAtStream(out, fatOff2, fat.data(), fat.size())) {
        cerr << "Failed to write FAT #2.\n";
        return false;
    }

    if (g.type == FatType::FAT32) {
        vector<uint8_t> fsinfo = buildFSInfo();
        if (!writeAtStream(out, static_cast<uint64_t>(g.reservedSectors + 1) * g.bytesPerSector, fsinfo.data(), fsinfo.size())) {
            cerr << "Failed to write FSInfo.\n";
            return false;
        }
        if (!writeAtStream(out, static_cast<uint64_t>(6) * g.bytesPerSector, boot.data(), boot.size())) {
            cerr << "Failed to write backup boot sector.\n";
            return false;
        }
    }

    out.flush();

    cout << "Done.\n";
    cout << "File: " << filename << "\n";
    cout << "Type: " << fatTypeName(g.type) << "\n";
    cout << "Size: " << sizeBytes << " B\n";
    cout << "Total sectors: " << g.totalSectors << "\n";
    cout << "Sectors per cluster: " << g.sectorsPerCluster << "\n";
    cout << "FAT size: " << ((g.type == FatType::FAT32) ? g.fatSize32 : g.fatSize16) << " sectors\n";
    return true;
}

static void writeConsoleText(const char* text) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut == INVALID_HANDLE_VALUE || hOut == nullptr) return;

    DWORD written = 0;
    WriteConsoleA(hOut, text, (DWORD)strlen(text), &written, nullptr);
}

static bool askYesNoConsole(const char* message) {
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);

    if (hIn == INVALID_HANDLE_VALUE || hIn == nullptr || hOut == INVALID_HANDLE_VALUE || hOut == nullptr) {
        return false;
    }

    DWORD written = 0;
    WriteConsoleA(hOut, message, (DWORD)strlen(message), &written, nullptr);
    FlushConsoleInputBuffer(hIn);

    for (;;) {
        INPUT_RECORD rec{};
        DWORD readCount = 0;

        if (!ReadConsoleInputA(hIn, &rec, 1, &readCount) || readCount == 0) {
            return false;
        }

        if (rec.EventType != KEY_EVENT) continue;
        const KEY_EVENT_RECORD& key = rec.Event.KeyEvent;
        if (!key.bKeyDown) continue;

        char ch = key.uChar.AsciiChar;
        if (ch == 'Y' || ch == 'y') {
            WriteConsoleA(hOut, "\r\n", 2, &written, nullptr);
            return true;
        }
        if (ch == 'N' || ch == 'n') {
            WriteConsoleA(hOut, "\r\n", 2, &written, nullptr);
            return false;
        }
    }
}


static bool formatImageFile(const string& filename, FatType forcedType) {
    fstream file(filename, ios::in | ios::out | ios::binary);
    if (!file) {
        cerr << "Failed to open image file.\n";
        return false;
    }

    file.seekg(0, ios::end);
    streampos endPos = file.tellg();
    if (endPos == streampos(-1)) {
        cerr << "Failed to read image size.\n";
        return false;
    }

    uint64_t sizeBytes = static_cast<uint64_t>(endPos);
    file.seekg(0, ios::beg);

    if (sizeBytes < 512 || (sizeBytes % 512) != 0) {
        cerr << "Invalid image size.\n";
        return false;
    }

    auto geomOpt = buildGeometry(sizeBytes, forcedType);
    if (!geomOpt.has_value()) {
        cerr << "Cannot rebuild FAT layout.\n";
        return false;
    }

    Geometry g = geomOpt.value();
    vector<uint8_t> boot = buildBootSector(g, "NO NAME", makeVolumeID());
    vector<uint8_t> fat = buildInitialFAT(g);

    cout << "WARNING: Boot sector, FAT tables, and root directory will be rewritten.\n";
    cout << "The raw data region is left untouched, but files may become inaccessible.\n";
    cout << "Continue? (Y/N): " << flush;

    char c = 0;
    if (!(cin >> c)) {
        cerr << "Failed to read confirmation.\n";
        return false;
    }

    cin.ignore(numeric_limits<streamsize>::max(), '\n');

    if (c != 'Y' && c != 'y') {
        cout << "Cancelled.\n";
        return true;
    }

    vector<FileRecord> emptyFiles;
    uint32_t nextCluster = 2;

    if (g.type == FatType::FAT32) {
        reserveClusterChain(fat, g.type, g.rootCluster, 1);
        nextCluster = g.rootCluster + 1;
    }

    if (!writeTargetRootAndFiles(file, g, "NO NAME", emptyFiles, fat, nextCluster)) {
        return false;
    }

    if (!writeAtStream(file, 0, boot.data(), boot.size())) {
        cerr << "Failed to write boot sector.\n";
        return false;
    }

    uint64_t fatBytes = fat.size();
    uint64_t fatOff1 = static_cast<uint64_t>(g.reservedSectors) * g.bytesPerSector;
    uint64_t fatOff2 = fatOff1 + fatBytes;

    if (!writeAtStream(file, fatOff1, fat.data(), fat.size())) {
        cerr << "Failed to write FAT #1.\n";
        return false;
    }
    if (!writeAtStream(file, fatOff2, fat.data(), fat.size())) {
        cerr << "Failed to write FAT #2.\n";
        return false;
    }

    if (g.type == FatType::FAT32) {
        vector<uint8_t> fsinfo = buildFSInfo();

        if (!writeAtStream(file, static_cast<uint64_t>(g.reservedSectors + 1) * g.bytesPerSector, fsinfo.data(), fsinfo.size())) {
            cerr << "Failed to write FSInfo.\n";
            return false;
        }

        if (!writeAtStream(file, static_cast<uint64_t>(6) * g.bytesPerSector, boot.data(), boot.size())) {
            cerr << "Failed to write backup boot sector.\n";
            return false;
        }
    }

    file.flush();

    cout << "Done.\n";
    cout << "File: " << filename << "\n";
    cout << "Type: " << fatTypeName(g.type) << "\n";
    cout << "Size: " << sizeBytes << " B\n";
    cout << "Total sectors: " << g.totalSectors << "\n";
    cout << "Sectors per cluster: " << g.sectorsPerCluster << "\n";
    cout << "FAT size: " << ((g.type == FatType::FAT32) ? g.fatSize32 : g.fatSize16) << " sectors\n";

    return true;
}

static bool formatRawVolume(const string& driveRaw, FatType forcedType) {
    string drive = driveRaw;
    if (!normalizeDrive(drive)) {
        cerr << "Invalid drive format. Example: E:\n";
        return false;
    }

    if (!drive.empty() && drive[0] == 'C') {
        cerr << "System drive is blocked.\n";
        return false;
    }

    HANDLE h = openVolume(drive);
    if (h == INVALID_HANDLE_VALUE) {
        cerr << "Failed to open volume.\n";
        return false;
    }

    if (!lockAndDismountVolume(h)) {
        cerr << "Failed to lock/dismount volume. Run as administrator.\n";
        CloseHandle(h);
        return false;
    }

    uint64_t length = 0;
    if (!getVolumeLength(h, length)) {
        cerr << "Failed to get volume size.\n";
        unlockVolume(h);
        CloseHandle(h);
        return false;
    }

    auto geomOpt = buildGeometry(length, forcedType);
    if (!geomOpt.has_value()) {
        cerr << "Cannot build FAT layout for this volume size.\n";
        unlockVolume(h);
        CloseHandle(h);
        return false;
    }

    Geometry g = geomOpt.value();

    writeConsoleText("WARNING: The volume structure will be rewritten.\r\n");
    writeConsoleText("Drive: ");
    writeConsoleText(drive.c_str());
    writeConsoleText("\r\n");
    writeConsoleText("Selected type: ");
    writeConsoleText(fatTypeName(g.type).c_str());
    writeConsoleText("\r\n");

    if (!askYesNoConsole("Continue? (Y/N): ")) {
        writeConsoleText("Cancelled.\r\n");
        unlockVolume(h);
        CloseHandle(h);
        return true;
    }

    vector<uint8_t> boot = buildBootSector(g, "NO NAME", makeVolumeID());
    vector<uint8_t> fat = buildInitialFAT(g);

    if (g.type == FatType::FAT32) {
        reserveClusterChain(fat, g.type, g.rootCluster, 1);
    }

    vector<FileRecord> emptyFiles;
    uint32_t nextCluster = (g.type == FatType::FAT32) ? (g.rootCluster + 1) : 2;

    if (!writeTargetRootAndFilesHandle(h, g, "NO NAME", emptyFiles, fat, nextCluster)) {
        unlockVolume(h);
        CloseHandle(h);
        return false;
    }

    if (!writeAtHandle(h, 0, boot.data(), boot.size())) {
        cerr << "Failed to write boot sector.\n";
        unlockVolume(h);
        CloseHandle(h);
        return false;
    }

    uint64_t fatBytes = fat.size();
    uint64_t fatOff1 = static_cast<uint64_t>(g.reservedSectors) * g.bytesPerSector;
    uint64_t fatOff2 = fatOff1 + fatBytes;

    if (!writeAtHandle(h, fatOff1, fat.data(), static_cast<DWORD>(fat.size()))) {
        cerr << "Failed to write FAT #1.\n";
        unlockVolume(h);
        CloseHandle(h);
        return false;
    }
    if (!writeAtHandle(h, fatOff2, fat.data(), static_cast<DWORD>(fat.size()))) {
        cerr << "Failed to write FAT #2.\n";
        unlockVolume(h);
        CloseHandle(h);
        return false;
    }

    if (g.type == FatType::FAT32) {
        vector<uint8_t> fsinfo = buildFSInfo();

        if (!writeAtHandle(h, static_cast<uint64_t>(g.reservedSectors + 1) * g.bytesPerSector, fsinfo.data(), static_cast<DWORD>(fsinfo.size()))) {
            cerr << "Failed to write FSInfo.\n";
            unlockVolume(h);
            CloseHandle(h);
            return false;
        }

        if (!writeAtHandle(h, static_cast<uint64_t>(6) * g.bytesPerSector, boot.data(), 512)) {
            cerr << "Failed to write backup boot sector.\n";
            unlockVolume(h);
            CloseHandle(h);
            return false;
        }
    }

    FlushFileBuffers(h);
    unlockVolume(h);
    CloseHandle(h);

    cout << "Done.\n";
    cout << "Drive: " << drive << "\n";
    cout << "Type: " << fatTypeName(g.type) << "\n";
    return true;
}

static bool doImg(const vector<string>& args, FatType forcedType) {
    if (args.size() < 2) {
        cerr << "img mode needs at least 2 arguments.\n";
        return false;
    }

    string filename = args[0];
    uint64_t sizeBytes = 0;
    if (!parseU64(args[1], sizeBytes)) {
        cerr << "Size must be a number in bytes.\n";
        return false;
    }

    vector<FileRecord> empty;
    if (!writeImageFile(filename, sizeBytes, forcedType, empty, "NO NAME")) return false;
    return true;
}

static bool doFmt(const vector<string>& args, FatType forcedType) {
    if (args.empty()) {
        cerr << "fmt mode needs image file.\n";
        return false;
    }
    if (args.size() > 1) {
        cerr << "Unexpected extra arguments in fmt mode.\n";
        return false;
    }

    return formatImageFile(args[0], forcedType);
}

static bool doConv(const vector<string>& args, FatType forcedType) {
    if (args.size() < 2) {
        cerr << "conv mode needs source and target image files.\n";
        return false;
    }
    if (args.size() > 2) {
        cerr << "Unexpected extra arguments in conv mode.\n";
        return false;
    }

    if (args[0] == args[1]) {
        cerr << "Source and target files must be different.\n";
        return false;
    }

    return convertImageFile(args[0], args[1], forcedType);
}

static bool doVol(const vector<string>& args, FatType forcedType) {
    if (args.empty()) {
        cerr << "vol mode needs a drive letter.\n";
        return false;
    }
    if (args.size() > 1) {
        cerr << "Unexpected extra arguments in vol mode.\n";
        return false;
    }

    return formatRawVolume(args[0], forcedType);
}

int main(int argc, char* argv[]) {
    ios::sync_with_stdio(false);
    cin.tie(nullptr);

    if (argc < 2) {
        usage();
        return 0;
    }

    string cmd = argv[1];
    vector<string> rest;
    for (int i = 2; i < argc; ++i) rest.emplace_back(argv[i]);

    FatType forcedType = FatType::Auto;
    vector<string> filtered;
    bool hasFlag = false;

    if (!parseTypeFlags(rest, forcedType, filtered, hasFlag)) return 1;

    if (cmd == "vol") {
        if (!doVol(filtered, forcedType)) return 1;
        return 0;
    }

    if (cmd == "img") {
        if (!doImg(filtered, forcedType)) return 1;
        return 0;
    }

    if (cmd == "fmt") {
        if (!doFmt(filtered, forcedType)) return 1;
        return 0;
    }

    if (cmd == "conv") {
        if (!doConv(filtered, forcedType)) return 1;
        return 0;
    }

    cerr << "Unknown mode: " << cmd << "\n";
    usage();
    return 1;
}