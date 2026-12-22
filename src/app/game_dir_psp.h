// Where the disc image and the saves are: the folder the game was started from, whatever its name.
#pragma once
#include <pspiofilemgr.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace hornet::psp {

inline bool file_exists(const std::string& path) {
    SceIoStat st;
    std::memset(&st, 0, sizeof st);
    return sceIoGetstat(path.c_str(), &st) >= 0;
}

inline std::string find_disc_below(const std::string& root, int depth) {
    const SceUID d = sceIoDopen(root.c_str());
    if (d < 0) return {};
    std::vector<std::string> dirs;
    SceIoDirent e;
    std::memset(&e, 0, sizeof e);
    while (sceIoDread(d, &e) > 0) {
        if (FIO_S_ISDIR(e.d_stat.st_mode) && e.d_name[0] != '.') dirs.push_back(root + "/" + e.d_name);
        std::memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
    for (const std::string& s : dirs)
        if (file_exists(s + "/daytona.chd")) return s + "/daytona.chd";
    if (depth > 0)
        for (const std::string& s : dirs)
            if (std::string f = find_disc_below(s, depth - 1); !f.empty()) return f;
    return {};
}

// `argv0`: the EBOOT's own path, as the PSP starts it. Else the current folder, else any folder below PSP/GAME (one level of
// categories too). `dir` ends with '/' or is empty.
inline std::string find_disc(const char* argv0, std::string& dir) {
    dir.clear();
    if (argv0) {
        const std::string self = argv0;
        const std::size_t slash = self.rfind('/');
        if (slash != std::string::npos) dir = self.substr(0, slash + 1);
    }
    std::string disc = dir + "daytona.chd";
    if (!file_exists(disc)) disc = "daytona.chd";
    if (!file_exists(disc)) disc = find_disc_below("ms0:/PSP/GAME", 1);
    if (disc.empty()) disc = find_disc_below("ef0:/PSP/GAME", 1);
    if (disc.empty()) return disc;
    if (dir.empty()) {
        const std::size_t slash = disc.rfind('/');
        if (slash != std::string::npos) dir = disc.substr(0, slash + 1);
    }
    return disc;
}

inline bool read_file(const std::string& path, std::vector<std::uint8_t>& out, std::size_t limit) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out.resize(limit);
    out.resize(std::fread(out.data(), 1, limit, f));
    std::fclose(f);
    return !out.empty();
}

// First whole into a second file, then into its place: a battery that dies in between costs no records.
inline bool write_file_safe(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    const std::string fresh = path + ".new";
    std::FILE* f = std::fopen(fresh.c_str(), "wb");
    if (!f) return false;
    bool good = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    good = std::fclose(f) == 0 && good;
    if (!good) return false;
    std::remove(path.c_str());
    return std::rename(fresh.c_str(), path.c_str()) == 0;
}

}  // namespace hornet::psp
