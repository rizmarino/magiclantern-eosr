// crx2mlv core: decode an EOS R lossless clip (every VIDF holds a 'CRXV' record = Canon CRX main header + the
// compressed tile/plane entries, each padded to 64 bytes) with LibRaw's CRX decoder and write a plain MLV with
// ML raw_pixblock-packed frames. Byte-for-byte the same output as crx2mlv.py (same header and block rules).
#include "crx2mlv_core.h"
#include "libraw/libraw.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

typedef std::vector<unsigned char> Bytes;

static inline uint32_t rd32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint16_t rd16(const unsigned char *p) { return p[0] | p[1] << 8; }
static inline void wr32(unsigned char *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static inline void wr16(unsigned char *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static inline uint64_t al64(uint64_t x) { return (x + 63) & ~(uint64_t)63; }

// ---- 64-bit file access, UTF-8 paths --------------------------------------------------------------------------
static FILE *uopen(const std::string &path, const char *mode)
{
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
    std::wstring m(mode, mode + strlen(mode));
    return _wfopen(w.c_str(), m.c_str());
#else
    return fopen(path.c_str(), mode);
#endif
}
static int useek(FILE *f, uint64_t off)
{
#ifdef _WIN32
    return _fseeki64(f, (__int64)off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}
static uint64_t usize(FILE *f)
{
#ifdef _WIN32
    _fseeki64(f, 0, SEEK_END); return (uint64_t)_ftelli64(f);
#else
    fseeko(f, 0, SEEK_END); return (uint64_t)ftello(f);
#endif
}
static bool uexists(const std::string &p) { FILE *f = uopen(p, "rb"); if (f) fclose(f); return f != nullptr; }
static void uremove(const std::string &p)
{
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, &w[0], n);
    _wremove(w.c_str());
#else
    remove(p.c_str());
#endif
}
static bool readat(FILE *f, uint64_t off, void *buf, size_t n)
{
    return useek(f, off) == 0 && fread(buf, 1, n, f) == n;
}

// ---- LibRaw CRX decoder (same subclass as crxdec.cpp) ---------------------------------------------------------
class CrxH : public LibRaw
{
public:
    int decode(unsigned char *cmp1, size_t cmp1n, char *blob, size_t blobn, std::vector<unsigned short> &out,
               int &w, int &h)
    {
        if (crxParseImageHeader(cmp1, 0, (uint32_t)cmp1n)) return -1;
        crx_data_header_t &hd = libraw_internal_data.unpacker_data.crx_header[0];
        w = hd.f_width; h = hd.f_height;
        out.assign((size_t)w * h, 0);
        libraw_internal_data.unpacker_data.crx_track_selected = 0;
        LibRaw_buffer_datastream *ds = new LibRaw_buffer_datastream(blob, blobn);
        libraw_internal_data.internal_data.input = ds;
        libraw_internal_data.unpacker_data.data_offset = 0;
        libraw_internal_data.unpacker_data.data_size = blobn;
        imgdata.sizes.raw_width = w; imgdata.sizes.raw_height = h; imgdata.sizes.raw_pitch = w * 2;
        imgdata.rawdata.raw_image = out.data();
        int rc = 0;
        try { crxLoadRaw(); }
        catch (...) { rc = -2; }
        imgdata.rawdata.raw_image = 0;
        libraw_internal_data.internal_data.input = 0;
        delete ds;
        return rc;
    }
};

// ML raw_pixblock order: bits MSB-first, then 16-bit little-endian words (= crx2mlv.py pack_ml)
static void pack_ml(const unsigned short *v, size_t n, int bpp, unsigned char *out)
{
    uint64_t acc = 0; int nb = 0; size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        acc = (acc << bpp) | v[i]; nb += bpp;
        while (nb >= 16) { nb -= 16; uint16_t wv = (uint16_t)(acc >> nb); out[o++] = wv; out[o++] = wv >> 8; }
    }
    if (nb > 0) {                                  // pad the last word with zero bits (np.packbits pads the byte)
        uint16_t wv = (uint16_t)(acc << (16 - nb));
        int bytes = (nb + 7) / 8;                  // packbits emits only the bytes that hold bits
        unsigned char be[2] = {(unsigned char)(wv >> 8), (unsigned char)wv};
        if (bytes == 2) { out[o++] = be[1]; out[o++] = be[0]; }
        else out[o++] = be[0];                     // odd byte count: never happens for even-width frames
    }
}

static void unpack_ml(const unsigned char *in, size_t n, int bpp, unsigned short *v)
{
    uint64_t acc = 0; int nb = 0; size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        while (nb < bpp) { acc = (acc << 16) | rd16(in + o); o += 2; nb += 16; }
        nb -= bpp; v[i] = (unsigned short)((acc >> nb) & ((1u << bpp) - 1));
    }
}

// ---- clip scan ------------------------------------------------------------------------------------------------
struct Blk { int part; uint64_t off; uint32_t size; char type[5]; };

struct Clip {
    std::vector<std::string> paths;
    std::vector<FILE *> fh;
    std::vector<uint64_t> sizes;
    Bytes hdr;                                     // output header blocks
    std::vector<Blk> vidf;                         // VIDF blocks in file order
    std::vector<std::pair<int, Blk>> seq;          // (vidf index, -) or (-1, block to copy) in file order
    int w = 0, h = 0, bpp = 0;
    uint16_t vclass = 0;
    ~Clip() { for (FILE *f : fh) if (f) fclose(f); }
};

static std::string part_name(const std::string &base, int k)
{
    char s[8]; snprintf(s, sizeof s, ".M%02d", k);
    return base + s;
}

// list the blocks of one part; stops (with a warning) at a damaged/truncated block
static bool list_blocks(FILE *f, uint64_t len, int part, std::vector<Blk> &out, std::string &warn)
{
    uint64_t o = 0;
    unsigned char h[8];
    while (o + 16 <= len) {
        if (!readat(f, o, h, 8)) { warn = "read error"; return false; }
        uint32_t sz = rd32(h + 4);
        if (sz < 16 || o + sz > len) {
            char m[96]; snprintf(m, sizeof m, "part %d: bad block size %u at %llu, rest of the part ignored",
                                 part, sz, (unsigned long long)o);
            warn = m; return true;
        }
        Blk b; b.part = part; b.off = o; b.size = sz; memcpy(b.type, h, 4); b.type[4] = 0;
        out.push_back(b);
        o += sz;
    }
    return true;
}

static bool open_clip(const std::string &src, Clip &c, std::string &err, std::vector<std::string> *warns)
{
    std::string base = src.size() > 4 ? src.substr(0, src.size() - 4) : src;
    c.paths.push_back(src);
    for (int k = 0; k < 100; k++) {
        std::string p = part_name(base, k);
        if (!uexists(p)) {                         // .M00 may be named with lower-case extension on some systems
            std::string q = p; q[q.size() - 3] = 'm';
            if (!uexists(q)) break;
            p = q;
        }
        c.paths.push_back(p);
    }
    for (auto &p : c.paths) {
        FILE *f = uopen(p, "rb");
        if (!f) { err = "cannot open " + p; return false; }
        c.fh.push_back(f); c.sizes.push_back(usize(f));
    }
    unsigned char m[64];
    if (c.sizes[0] < 64 || !readat(c.fh[0], 0, m, 64) || memcmp(m, "MLVI", 4)) { err = "not an MLV file"; return false; }
    c.vclass = rd16(m + 32);

    std::vector<std::vector<Blk>> all(c.paths.size());
    for (size_t k = 0; k < c.paths.size(); k++) {
        std::string warn;
        if (!list_blocks(c.fh[k], c.sizes[k], (int)k, all[k], warn)) { err = warn; return false; }
        if (!warn.empty() && warns) warns->push_back(warn);
    }
    // header: blocks of part 0 before the first VIDF, minus verify frames
    for (auto &b : all[0]) {
        if (!memcmp(b.type, "VIDF", 4)) break;
        if (!memcmp(b.type, "RAWV", 4) || (!memcmp(b.type, "RAWC", 4) && b.size > 64)) continue;
        size_t at = c.hdr.size();
        c.hdr.resize(at + b.size);
        if (!readat(c.fh[0], b.off, &c.hdr[at], b.size)) { err = "read error"; return false; }
        unsigned char *blk = &c.hdr[at];
        if (!memcmp(b.type, "MLVI", 4)) {
            wr16(blk + 32, 1);                     // plain RAW video class
            wr16(blk + 24, 0); wr16(blk + 26, 1);  // file 0 of 1
        }
        if (!memcmp(b.type, "RAWI", 4) && b.size >= 48) {
            c.w = rd16(blk + 16); c.h = rd16(blk + 18);
            c.bpp = (int)rd32(blk + 44);
        }
    }
    static const char *skip[] = {"RAWC", "RAWV", "MLVI", "RAWI", "IDNT", "RTCI", "WAVI", "EXPO", "LENS", "WBAL"};
    bool hdr_done = false;
    for (auto &blks : all) {
        const char *prev = nullptr;
        for (auto &b : blks) {
            if (!memcmp(b.type, "VIDF", 4)) {
                hdr_done = true;
                c.seq.push_back({(int)c.vidf.size(), b}); c.vidf.push_back(b);
            } else {
                bool skipped = !hdr_done;
                for (const char *s : skip) if (!memcmp(b.type, s, 4)) skipped = true;
                if (!skipped && (memcmp(b.type, "NULL", 4) || (prev && !memcmp(prev, "AUDF", 4))))
                    c.seq.push_back({-1, b});
            }
            prev = b.type;
        }
    }
    return true;
}

int crx2mlv_probe(const std::string &src, Crx2MlvInfo &info, std::string &err)
{
    Clip c;
    if (!open_clip(src, c, err, nullptr)) return CRX2MLV_ERROR;
    info.parts = (int)c.paths.size(); info.frames = (int)c.vidf.size();
    info.width = c.w; info.height = c.h; info.bpp = c.bpp;
    info.lossless = (c.vclass & 0x1000) != 0;
    return info.lossless ? CRX2MLV_OK : CRX2MLV_NOTLOSSLESS;
}

std::string crx2mlv_default_out(const std::string &src)
{
    return (src.size() > 4 ? src.substr(0, src.size() - 4) : src) + "_RAW.MLV";
}

// decode VIDF block bytes -> frame no, packed pixels (or error text)
static bool decode_frame(CrxH &dec, Bytes &blk, int w, int h, int bpp, std::vector<unsigned short> &px,
                         Bytes &packed, std::string &err)
{
    const unsigned char *b = blk.data();
    size_t n = blk.size();
    uint32_t space = rd32(b + 28);
    uint64_t q = 32 + (uint64_t)space;
    if (q + 192 > n || memcmp(b + q, "CRXV", 4)) { err = "not a lossless (CRXV) frame"; return false; }
    uint32_t cnt = rd32(b + q + 8), hs = rd32(b + q + 12);
    if (cnt > 40 || q + 192 + hs > n) { err = "bad CRXV record"; return false; }
    std::vector<unsigned char> cmp1(b + q + 192, b + q + 192 + hs);
    std::vector<char> sample;
    uint64_t e = q + 192 + al64(hs);
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t s = rd32(b + q + 32 + 4 * i);
        if (!s) continue;
        if (e + s > n) { err = "CRXV entry past the block end"; return false; }
        sample.insert(sample.end(), b + e, b + e + s);
        e += al64(s);
    }
    int fw = 0, fh = 0;
    int rc = dec.decode(cmp1.data(), cmp1.size(), sample.data(), sample.size(), px, fw, fh);
    if (rc) { err = "decode failed " + std::to_string(rc); return false; }
    if ((size_t)fw * fh != (size_t)w * h) {
        err = "decoded " + std::to_string((size_t)fw * fh) + " px, expected " + std::to_string(w) + "x" + std::to_string(h);
        return false;
    }
    unsigned short mx = 0;
    for (unsigned short v : px) mx = std::max(mx, v);
    if (mx >= (1u << bpp)) { err = "value " + std::to_string(mx) + " exceeds " + std::to_string(bpp) + " bits"; return false; }
    packed.resize((size_t)w * h * bpp / 8);
    pack_ml(px.data(), px.size(), bpp, packed.data());
    return true;
}

int crx2mlv_convert(const std::string &src, const std::string &out, const Crx2MlvOpts &o)
{
    auto log = [&](const std::string &s) { if (o.log) o.log(s); };
    Clip c;
    std::string err;
    std::vector<std::string> warns;
    if (!open_clip(src, c, err, &warns)) { log("error: " + err); return CRX2MLV_ERROR; }
    for (auto &w : warns) log("warning: " + w);
    if (!(c.vclass & 0x1000)) { log("not a lossless clip (plain raw: open it in MLV App as it is)"); return CRX2MLV_NOTLOSSLESS; }
    if (!c.w || !c.h || !c.bpp) { log("error: no RAWI block"); return CRX2MLV_ERROR; }
    const int n = (int)c.vidf.size();
    const size_t frame_bytes = (size_t)c.w * c.h * c.bpp / 8;
    {
        char s[200];
        snprintf(s, sizeof s, "%d part(s), %d frames, %dx%d %d-bit", (int)c.paths.size(), n, c.w, c.h, c.bpp);
        log(s);
    }
    wr32(&c.hdr[36], n);                               // MLVI frame count

    FILE *fo = uopen(out, "wb");
    if (!fo) { log("error: cannot create " + out); return CRX2MLV_ERROR; }
    std::unique_ptr<char[]> obuf(new char[8 << 20]);
    setvbuf(fo, obuf.get(), _IOFBF, 8 << 20);
    bool werr = fwrite(c.hdr.data(), 1, c.hdr.size(), fo) != c.hdr.size();

    // seq position of each VIDF, to write frames and copied blocks in file order
    std::vector<size_t> seqpos(n);
    for (size_t i = 0; i < c.seq.size(); i++) if (c.seq[i].first >= 0) seqpos[c.seq[i].first] = i;

    int nthreads = o.threads > 0 ? o.threads : (int)std::max(1u, std::thread::hardware_concurrency());
    nthreads = std::min(nthreads, std::max(1, n));
    std::mutex mu;
    std::condition_variable cv;
    size_t next_seq = 0;                               // next seq entry to be written
    std::atomic<int> next_job{0};
    std::atomic<bool> stop{false};
    int done = 0, nblk = 0;
    std::vector<std::pair<int, std::string>> bad;
    std::string fatal;

    auto copy_blocks_upto = [&](size_t limit) {        // with mu held: write copy-blocks until a VIDF / limit
        while (next_seq < limit && next_seq < c.seq.size() && c.seq[next_seq].first < 0) {
            const Blk &b = c.seq[next_seq].second;
            Bytes tmp(b.size);
            if (!readat(c.fh[b.part], b.off, tmp.data(), b.size) || fwrite(tmp.data(), 1, b.size, fo) != b.size)
                werr = true;
            nblk++; next_seq++;
        }
    };

    auto worker = [&]() {
        CrxH dec;
        std::vector<FILE *> fh;                        // own handles: no shared file position
        for (auto &p : c.paths) fh.push_back(uopen(p, "rb"));
        Bytes blk, packed;
        std::vector<unsigned short> px;
        for (;;) {
            int j = next_job.fetch_add(1);
            if (j >= n || stop) break;
            const Blk &b = c.vidf[j];
            std::string e;
            bool ok = false;
            blk.resize(b.size);
            if (!fh[b.part] || !readat(fh[b.part], b.off, blk.data(), b.size)) e = "read error";
            else ok = decode_frame(dec, blk, c.w, c.h, c.bpp, px, packed, e);
            std::unique_lock<std::mutex> lk(mu);
            cv.wait(lk, [&] { copy_blocks_upto(seqpos[j]); return next_seq == seqpos[j] || stop; });
            if (stop) break;
            if (ok) {
                unsigned char vh[32];
                memcpy(vh, "VIDF", 4); wr32(vh + 4, (uint32_t)(32 + frame_bytes));
                memcpy(vh + 8, blk.data() + 8, 20);    // timestamp, frame number, crop/pan
                wr32(vh + 28, 0);
                if (fwrite(vh, 1, 32, fo) != 32 || fwrite(packed.data(), 1, frame_bytes, fo) != frame_bytes) {
                    fatal = "write error (disk full?)"; stop = true;
                }
                done++;
            } else {
                bad.push_back({(int)rd32(blk.data() + 16), e});
            }
            next_seq++;
            if (o.cancel && *o.cancel) stop = true;
            int d = done;
            lk.unlock();
            cv.notify_all();
            if (o.progress) o.progress(d, n);
        }
        for (FILE *f : fh) if (f) fclose(f);
        cv.notify_all();
    };
    std::vector<std::thread> th;
    for (int i = 0; i < nthreads; i++) th.emplace_back(worker);
    for (auto &t : th) t.join();
    if (!stop) { std::lock_guard<std::mutex> lk(mu); copy_blocks_upto(c.seq.size()); }   // blocks after the last frame
    if (werr && fatal.empty()) fatal = "write error (disk full?)";
    if (!bad.empty() && fatal.empty()) {
        wr32(&c.hdr[36], n - (int)bad.size());
        fflush(fo); useek(fo, 0); fwrite(c.hdr.data(), 1, c.hdr.size(), fo);
    }
    if (fclose(fo) != 0 && fatal.empty()) fatal = "write error (disk full?)";
    if (o.cancel && *o.cancel) { uremove(out); log("cancelled, partial output deleted"); return CRX2MLV_CANCELLED; }
    if (!fatal.empty()) { uremove(out); log("error: " + fatal); return CRX2MLV_ERROR; }
    if (nblk) log("  " + std::to_string(nblk) + " other blocks copied (audio etc.)");
    if (!bad.empty()) {
        char s[300];
        snprintf(s, sizeof s, "!! %d frames failed to decode, first: frame %d: %s", (int)bad.size(), bad[0].first,
                 bad[0].second.c_str());
        log(s);
    }
    log("wrote " + std::to_string(done) + " frames");

    if (o.check > 0) {                                 // re-read the output and compare with a fresh decode
        FILE *f = uopen(out, "rb");
        uint64_t len = f ? usize(f) : 0;
        std::vector<Blk> ob;
        std::string w;
        if (f) list_blocks(f, len, 0, ob, w);
        CrxH dec;
        int checked = 0, mism = 0;
        std::vector<unsigned short> got(c.w * (size_t)c.h), ref;
        Bytes buf, packed, blk;
        for (auto &b : ob) {
            if (memcmp(b.type, "VIDF", 4)) continue;
            if (checked >= o.check) break;
            buf.resize(b.size);
            readat(f, b.off, buf.data(), b.size);
            uint32_t fno = rd32(buf.data() + 16);
            const Blk *src_b = nullptr;              // find the source VIDF with that frame number
            unsigned char hh[20];
            for (auto &v : c.vidf) { readat(c.fh[v.part], v.off, hh, 20); if (rd32(hh + 16) == fno) { src_b = &v; break; } }
            bool ok = false;
            std::string e;
            if (src_b) {
                blk.resize(src_b->size);
                readat(c.fh[src_b->part], src_b->off, blk.data(), src_b->size);
                if (decode_frame(dec, blk, c.w, c.h, c.bpp, ref, packed, e)) {
                    unpack_ml(buf.data() + 32, got.size(), c.bpp, got.data());
                    ok = got == ref;
                }
            }
            if (!ok) mism++;
            log("  check frame " + std::to_string(fno) + ": " + (ok ? "OK" : "MISMATCH"));
            checked++;
        }
        if (f) fclose(f);
        if (mism) return CRX2MLV_BADFRAMES;
    }
    return bad.empty() ? CRX2MLV_OK : CRX2MLV_BADFRAMES;
}
