// crx2mlv core: EOS R lossless (CRX) MLV -> plain uncompressed MLV, same output as crx2mlv.py.
// Shared by the command-line tool (crx2mlv_cli.cpp) and the Windows GUI (crx2mlv_gui.cpp).
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

struct Crx2MlvInfo {
    int parts = 0, frames = 0, width = 0, height = 0, bpp = 0;
    bool lossless = false;
};

struct Crx2MlvOpts {
    int check = 0;                              // re-read and compare this many frames of the output
    int threads = 0;                            // 0 = number of CPUs
    std::function<void(const std::string &)> log;            // status lines
    std::function<void(int done, int total)> progress;       // frames written so far
    std::atomic<bool> *cancel = nullptr;        // set to stop; the partial output is deleted
};

enum { CRX2MLV_OK = 0, CRX2MLV_BADFRAMES = 1, CRX2MLV_ERROR = 2, CRX2MLV_CANCELLED = 3, CRX2MLV_NOTLOSSLESS = 4 };

// Paths are UTF-8 (converted to UTF-16 on Windows).
int crx2mlv_probe(const std::string &src, Crx2MlvInfo &info, std::string &err);
int crx2mlv_convert(const std::string &src, const std::string &out, const Crx2MlvOpts &opts);
std::string crx2mlv_default_out(const std::string &src);   // CLIP.MLV -> CLIP_RAW.MLV
