// crx2mlv (command line): EOS R lossless MLV -> uncompressed MLV for MLV App / mlv_dump.
//   crx2mlv CLIP.MLV [OUT.MLV] [--check N] [--threads N]     (.M00, .M01 ... parts are picked up automatically)
//   Several clips: crx2mlv A.MLV B.MLV ... (each -> A_RAW.MLV next to it; or --out DIR)
#include "crx2mlv_core.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
static std::string u8(const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    s.resize(n - 1);
    return s;
}
#endif

static std::string basename_of(const std::string &p)
{
    size_t k = p.find_last_of("/\\");
    return k == std::string::npos ? p : p.substr(k + 1);
}

int main(int argc, char **argv)
{
    std::vector<std::string> a;
#ifdef _WIN32
    int wargc = 0;
    wchar_t **wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    for (int i = 1; i < wargc; i++) a.push_back(u8(wargv[i]));
    SetConsoleOutputCP(CP_UTF8);
#else
    for (int i = 1; i < argc; i++) a.push_back(argv[i]);
#endif
    Crx2MlvOpts o;
    std::string outdir;
    std::vector<std::string> files;
    for (size_t i = 0; i < a.size(); i++) {
        if (a[i] == "--check" && i + 1 < a.size()) o.check = atoi(a[++i].c_str());
        else if (a[i] == "--threads" && i + 1 < a.size()) o.threads = atoi(a[++i].c_str());
        else if (a[i] == "--out" && i + 1 < a.size()) outdir = a[++i];
        else if (a[i] == "-h" || a[i] == "--help") files.clear(), files.push_back("");
        else files.push_back(a[i]);
    }
    if (files.empty() || files[0].empty()) {
        fprintf(stderr,
                "crx2mlv: EOS R lossless MLV -> uncompressed MLV (for MLV App, mlv_dump)\n"
                "usage: crx2mlv CLIP.MLV [OUT.MLV] [--check N] [--threads N]\n"
                "       crx2mlv A.MLV B.MLV ... [--out DIR]   (each -> <name>_RAW.MLV)\n"
                "  .M00, .M01 ... parts are picked up automatically; --check N re-reads N frames and verifies them\n");
        return 2;
    }
    // "CLIP.MLV OUT.MLV": second name is the output when it doesn't exist yet as a clip and only 2 names were given
    std::vector<std::pair<std::string, std::string>> jobs;
    if (files.size() == 2 && outdir.empty()) {
        FILE *f = fopen(files[1].c_str(), "rb");
        bool exists = f != nullptr; if (f) fclose(f);
        if (!exists) jobs.push_back({files[0], files[1]});
    }
    if (jobs.empty())
        for (auto &f : files) {
            std::string out = crx2mlv_default_out(f);
            if (!outdir.empty()) {
                std::string sep = (outdir.back() == '/' || outdir.back() == '\\') ? "" : "/";
                out = outdir + sep + basename_of(out);
            }
            jobs.push_back({f, out});
        }
    std::mutex pm;
    int last = -1, worst = 0;
    o.log = [&](const std::string &s) { std::lock_guard<std::mutex> lk(pm); printf("%s\n", s.c_str()); fflush(stdout); };
    o.progress = [&](int d, int n) {
        std::lock_guard<std::mutex> lk(pm);
        if (d % 50 == 0 && d != last) { last = d; printf("  %d/%d frames\n", d, n); fflush(stdout); }
    };
    for (auto &j : jobs) {
        printf("%s -> %s\n", j.first.c_str(), j.second.c_str());
        auto t0 = std::chrono::steady_clock::now();
        last = -1;
        int rc = crx2mlv_convert(j.first, j.second, o);
        double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        printf("  %s in %.0f s\n", rc == CRX2MLV_OK ? "done" : rc == CRX2MLV_NOTLOSSLESS ? "skipped" : "FAILED", s);
        if (rc != CRX2MLV_OK && rc != CRX2MLV_NOTLOSSLESS) worst = 1;
    }
    return worst;
}
