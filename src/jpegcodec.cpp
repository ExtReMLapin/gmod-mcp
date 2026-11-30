// Baseline JPEG encoder and decoder, and the area-average reduction used by the compact default of `screenshot` (Issue #40).
// Written for this module (no third-party code): sequential Huffman only, 8 bits, 1 or 3 components, no arithmetic coding, no
// progressive scans. The encoder writes the standard tables of ITU T.81 annex K (4:2:0); the decoder reads any sampling up to 2x2
// and restart intervals, which is what the engine's own `jpeg` command writes.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "imagecap.h"

namespace imagecap {

namespace {

const int kZigzag[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                         41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                         30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

// Standard quantization tables (natural order) and Huffman tables (T.81 K.1 - K.6).
const int kLumQ[64] = {16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,  14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
                       18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,  49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
const int kChrQ[64] = {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
                       99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};

const unsigned char kDcLumBits[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
const unsigned char kDcChrBits[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
const unsigned char kDcVals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
const unsigned char kAcLumBits[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
const unsigned char kAcLumVals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1,
    0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56,
    0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85,
    0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa,
    0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6,
    0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0xfa};
const unsigned char kAcChrBits[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
const unsigned char kAcChrVals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42,
    0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19,
    0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55,
    0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8,
    0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4,
    0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0xfa};

// cos((2x+1) u pi / 16) * c(u) / 2, for the 8-point DCT: C[u][x].
struct DctTable {
    double c[8][8];
    DctTable() {
        const double pi = 3.14159265358979323846;
        for (int u = 0; u < 8; ++u)
            for (int x = 0; x < 8; ++x) c[u][x] = (u == 0 ? std::sqrt(0.125) : 0.5) * std::cos((2 * x + 1) * u * pi / 16.0);
    }
};
const DctTable &dct_table() {
    static const DctTable t;
    return t;
}

void fdct(const double in[64], double out[64]) {
    const DctTable &t = dct_table();
    double tmp[64];
    for (int y = 0; y < 8; ++y)
        for (int u = 0; u < 8; ++u) {
            double s = 0;
            for (int x = 0; x < 8; ++x) s += in[y * 8 + x] * t.c[u][x];
            tmp[y * 8 + u] = s;
        }
    for (int u = 0; u < 8; ++u)
        for (int v = 0; v < 8; ++v) {
            double s = 0;
            for (int y = 0; y < 8; ++y) s += tmp[y * 8 + u] * t.c[v][y];
            out[v * 8 + u] = s;
        }
}

void idct(const double in[64], double out[64]) {
    const DctTable &t = dct_table();
    double tmp[64];
    for (int v = 0; v < 8; ++v)
        for (int x = 0; x < 8; ++x) {
            double s = 0;
            for (int u = 0; u < 8; ++u) s += in[v * 8 + u] * t.c[u][x];
            tmp[v * 8 + x] = s;
        }
    for (int x = 0; x < 8; ++x)
        for (int y = 0; y < 8; ++y) {
            double s = 0;
            for (int v = 0; v < 8; ++v) s += tmp[v * 8 + x] * t.c[v][y];
            out[y * 8 + x] = s;
        }
}

// --- Encoder ---

struct HuffCode {
    unsigned short code[256];
    unsigned char len[256];
    HuffCode() {
        std::memset(code, 0, sizeof code);
        std::memset(len, 0, sizeof len);
    }
    void build(const unsigned char bits[16], const unsigned char *vals) {
        unsigned c = 0;
        int k = 0;
        for (int l = 1; l <= 16; ++l) {
            for (int i = 0; i < bits[l - 1]; ++i) {
                code[vals[k]] = (unsigned short)c;
                len[vals[k]] = (unsigned char)l;
                ++k;
                ++c;
            }
            c <<= 1;
        }
    }
};

struct BitWriter {
    std::string &out;
    uint32_t acc = 0;
    int n = 0;
    explicit BitWriter(std::string &o) : out(o) {}
    void put(unsigned code, int len) {
        acc = (acc << len) | (code & ((1u << len) - 1));
        n += len;
        while (n >= 8) {
            unsigned char b = (unsigned char)((acc >> (n - 8)) & 0xff);
            out.push_back((char)b);
            if (b == 0xff) out.push_back(0);
            n -= 8;
        }
    }
    void flush() {
        if (n > 0) put(0x7f, 8 - n);  // pad with 1 bits
    }
};

int category(int v) {
    int a = v < 0 ? -v : v, s = 0;
    while (a) {
        ++s;
        a >>= 1;
    }
    return s;
}

struct Quant {
    int q[64];  // natural order
};
Quant make_quant(const int base[64], int quality) {
    quality = std::max(1, std::min(100, quality));
    int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    Quant r;
    for (int i = 0; i < 64; ++i) r.q[i] = std::max(1, std::min(255, (base[i] * scale + 50) / 100));
    return r;
}

void put16(std::string &s, unsigned v) {
    s.push_back((char)(v >> 8));
    s.push_back((char)(v & 255));
}

void write_dqt(std::string &o, int id, const Quant &q) {
    o += std::string("\xff\xdb", 2);
    put16(o, 67);
    o.push_back((char)id);
    for (int i = 0; i < 64; ++i) o.push_back((char)q.q[kZigzag[i]]);
}

void write_dht(std::string &o, int cls_id, const unsigned char bits[16], const unsigned char *vals, int nvals) {
    o += std::string("\xff\xc4", 2);
    put16(o, 2 + 1 + 16 + nvals);
    o.push_back((char)cls_id);
    o.append((const char *)bits, 16);
    o.append((const char *)vals, (size_t)nvals);
}

// One 8x8 block of samples (already level-shifted by -128) to the stream. Returns false when a symbol has no code.
bool encode_block(BitWriter &bw, const double samples[64], const Quant &q, int &prev_dc, const HuffCode &dc, const HuffCode &ac) {
    double f[64];
    fdct(samples, f);
    int zz[64];
    for (int i = 0; i < 64; ++i) {
        double v = f[kZigzag[i]] / q.q[kZigzag[i]];
        zz[i] = (int)std::lround(v);
    }
    int diff = zz[0] - prev_dc;
    prev_dc = zz[0];
    int s = category(diff);
    if (!dc.len[s]) return false;
    bw.put(dc.code[s], dc.len[s]);
    if (s) bw.put((unsigned)(diff < 0 ? diff + (1 << s) - 1 : diff), s);
    int run = 0;
    for (int i = 1; i < 64; ++i) {
        if (zz[i] == 0) {
            ++run;
            continue;
        }
        while (run > 15) {
            if (!ac.len[0xf0]) return false;
            bw.put(ac.code[0xf0], ac.len[0xf0]);
            run -= 16;
        }
        int sz = category(zz[i]);
        int sym = (run << 4) | sz;
        if (sz > 10 || !ac.len[sym]) return false;
        bw.put(ac.code[sym], ac.len[sym]);
        bw.put((unsigned)(zz[i] < 0 ? zz[i] + (1 << sz) - 1 : zz[i]), sz);
        run = 0;
    }
    if (run > 0) {
        if (!ac.len[0x00]) return false;
        bw.put(ac.code[0x00], ac.len[0x00]);
    }
    return true;
}

// --- Decoder ---

struct HuffDec {
    bool present = false;
    int mincode[17], maxcode[18], valptr[17];
    unsigned char vals[256];
    void build(const unsigned char bits[16], const unsigned char *v, int n) {
        std::memcpy(vals, v, (size_t)n);
        int code = 0, k = 0;
        for (int l = 1; l <= 16; ++l) {
            valptr[l] = k;
            mincode[l] = code;
            code += bits[l - 1];
            k += bits[l - 1];
            maxcode[l] = bits[l - 1] ? code - 1 : -1;
            code <<= 1;
        }
        maxcode[17] = 0x7fffffff;
        present = true;
    }
};

struct BitReader {
    const unsigned char *p, *end;
    uint32_t acc = 0;
    int n = 0;
    bool hit_marker = false;
    BitReader(const unsigned char *a, const unsigned char *b) : p(a), end(b) {}
    int bit() {
        if (n == 0) {
            int b = 0;
            if (!hit_marker && p < end) {
                b = *p++;
                if (b == 0xff) {
                    int b2 = p < end ? *p : 0xd9;
                    if (b2 == 0) ++p;
                    else {
                        hit_marker = true;  // a marker inside the data: feed zeros until the caller realigns
                        --p;
                        b = 0;
                    }
                }
            }
            acc = (uint32_t)b;
            n = 8;
        }
        --n;
        return (int)((acc >> n) & 1);
    }
    int bits(int k) {
        int v = 0;
        for (int i = 0; i < k; ++i) v = (v << 1) | bit();
        return v;
    }
    void reset() {
        n = 0;
        acc = 0;
    }
};

int decode_symbol(BitReader &br, const HuffDec &h) {
    int code = 0;
    for (int l = 1; l <= 16; ++l) {
        code = (code << 1) | br.bit();
        if (h.maxcode[l] >= 0 && code <= h.maxcode[l] && code >= h.mincode[l]) return h.vals[h.valptr[l] + code - h.mincode[l]];
    }
    return -1;
}

int extend(int v, int s) { return s == 0 ? 0 : (v < (1 << (s - 1)) ? v - (1 << s) + 1 : v); }

struct Comp {
    int id = 0, h = 1, v = 1, tq = 0, td = 0, ta = 0;
    int bw = 0, bh = 0;  // blocks across and down (covering the MCUs)
    std::vector<unsigned char> plane;  // bw*8 x bh*8
    int prev_dc = 0;
};

unsigned rd16(const unsigned char *p) { return ((unsigned)p[0] << 8) | p[1]; }

unsigned char clamp8(double v) { return (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : (int)std::lround(v)); }

}  // namespace

std::string encode_jpeg(const Rgb &img, int quality) {
    if (img.w <= 0 || img.h <= 0 || img.w > 65535 || img.h > 65535 || img.px.size() != (size_t)img.w * img.h * 3) return "";
    Quant ql = make_quant(kLumQ, quality), qc = make_quant(kChrQ, quality);
    HuffCode dcl, dcc, acl, acc_;
    dcl.build(kDcLumBits, kDcVals);
    dcc.build(kDcChrBits, kDcVals);
    acl.build(kAcLumBits, kAcLumVals);
    acc_.build(kAcChrBits, kAcChrVals);

    const int mw = (img.w + 15) / 16, mh = (img.h + 15) / 16;
    const int yw = mw * 16, yh = mh * 16;  // padded luma size
    std::vector<float> Y((size_t)yw * yh), Cb((size_t)yw * yh), Cr((size_t)yw * yh);
    for (int y = 0; y < yh; ++y) {
        int sy = std::min(y, img.h - 1);
        for (int x = 0; x < yw; ++x) {
            int sx = std::min(x, img.w - 1);
            const unsigned char *p = &img.px[((size_t)sy * img.w + sx) * 3];
            double r = p[0], g = p[1], b = p[2];
            size_t i = (size_t)y * yw + x;
            Y[i] = (float)(0.299 * r + 0.587 * g + 0.114 * b - 128.0);
            Cb[i] = (float)(-0.168736 * r - 0.331264 * g + 0.5 * b);
            Cr[i] = (float)(0.5 * r - 0.418688 * g - 0.081312 * b);
        }
    }
    std::string out;
    out += std::string("\xff\xd8", 2);
    out += std::string("\xff\xe0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00", 18);
    write_dqt(out, 0, ql);
    write_dqt(out, 1, qc);
    out += std::string("\xff\xc0", 2);
    put16(out, 17);
    out.push_back(8);
    put16(out, (unsigned)img.h);
    put16(out, (unsigned)img.w);
    out.push_back(3);
    const unsigned char sof[9] = {1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1};
    out.append((const char *)sof, 9);
    write_dht(out, 0x00, kDcLumBits, kDcVals, 12);
    write_dht(out, 0x10, kAcLumBits, kAcLumVals, 162);
    write_dht(out, 0x01, kDcChrBits, kDcVals, 12);
    write_dht(out, 0x11, kAcChrBits, kAcChrVals, 162);
    out += std::string("\xff\xda", 2);
    put16(out, 12);
    out.push_back(3);
    const unsigned char sos[9] = {1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0};
    out.append((const char *)sos, 9);

    BitWriter bw(out);
    int pdy = 0, pdb = 0, pdr = 0;
    double blk[64];
    for (int my = 0; my < mh; ++my)
        for (int mx = 0; mx < mw; ++mx) {
            for (int by = 0; by < 2; ++by)
                for (int bx = 0; bx < 2; ++bx) {
                    for (int y = 0; y < 8; ++y)
                        for (int x = 0; x < 8; ++x) blk[y * 8 + x] = Y[(size_t)(my * 16 + by * 8 + y) * yw + (mx * 16 + bx * 8 + x)];
                    if (!encode_block(bw, blk, ql, pdy, dcl, acl)) return "";
                }
            for (int c = 0; c < 2; ++c) {
                const std::vector<float> &P = c == 0 ? Cb : Cr;
                for (int y = 0; y < 8; ++y)
                    for (int x = 0; x < 8; ++x) {
                        size_t i0 = (size_t)(my * 16 + y * 2) * yw + (mx * 16 + x * 2);
                        blk[y * 8 + x] = (P[i0] + P[i0 + 1] + P[i0 + yw] + P[i0 + yw + 1]) * 0.25;
                    }
                if (!encode_block(bw, blk, qc, c == 0 ? pdb : pdr, dcc, acc_)) return "";
            }
        }
    bw.flush();
    out += std::string("\xff\xd9", 2);
    return out;
}

bool decode_jpeg(const std::string &bytes, Rgb &out, std::string &err) {
    const unsigned char *d = (const unsigned char *)bytes.data();
    const size_t n = bytes.size();
    if (n < 4 || d[0] != 0xff || d[1] != 0xd8) {
        err = "not a JPEG";
        return false;
    }
    int qt[4][64];
    bool qt_set[4] = {false, false, false, false};
    HuffDec dc[4], ac[4];
    Comp comp[3];
    int ncomp = 0, W = 0, H = 0, restart = 0, hmax = 1, vmax = 1;
    bool have_sof = false;
    size_t pos = 2;
    while (pos + 4 <= n) {
        if (d[pos] != 0xff) {
            ++pos;
            continue;
        }
        int m = d[pos + 1];
        if (m == 0xff) {
            ++pos;
            continue;
        }
        if (m == 0xd8 || m == 0x01 || (m >= 0xd0 && m <= 0xd7) || m == 0) {
            pos += 2;
            continue;
        }
        if (m == 0xd9) break;
        size_t len = rd16(d + pos + 2);
        if (len < 2 || pos + 2 + len > n) {
            err = "truncated JPEG";
            return false;
        }
        const unsigned char *s = d + pos + 4;
        const unsigned char *se = d + pos + 2 + len;
        if (m == 0xdb) {
            while (s < se) {
                int pq = s[0] >> 4, id = s[0] & 15;
                ++s;
                if (id > 3 || s + (pq ? 128 : 64) > se) {
                    err = "bad quantization table";
                    return false;
                }
                for (int i = 0; i < 64; ++i) {
                    qt[id][kZigzag[i]] = pq ? (int)rd16(s + i * 2) : s[i];
                }
                s += pq ? 128 : 64;
                qt_set[id] = true;
            }
        } else if (m == 0xc4) {
            while (s + 17 <= se) {
                int tc = s[0] >> 4, id = s[0] & 15;
                int total = 0;
                for (int i = 0; i < 16; ++i) total += s[1 + i];
                if (id > 3 || tc > 1 || total > 256 || s + 17 + total > se) {
                    err = "bad Huffman table";
                    return false;
                }
                (tc == 0 ? dc : ac)[id].build(s + 1, s + 17, total);
                s += 17 + total;
            }
        } else if (m == 0xdd) {
            if (len >= 4) restart = (int)rd16(s);
        } else if (m == 0xc0 || m == 0xc1) {
            if (s + 6 > se || s[0] != 8) {
                err = "only 8-bit JPEG is supported";
                return false;
            }
            H = (int)rd16(s + 1);
            W = (int)rd16(s + 3);
            ncomp = s[5];
            if ((ncomp != 1 && ncomp != 3) || s + 6 + ncomp * 3 > se) {
                err = "only gray or YCbCr JPEG is supported";
                return false;
            }
            for (int i = 0; i < ncomp; ++i) {
                comp[i].id = s[6 + i * 3];
                comp[i].h = s[7 + i * 3] >> 4;
                comp[i].v = s[7 + i * 3] & 15;
                comp[i].tq = s[8 + i * 3];
                if (comp[i].h < 1 || comp[i].h > 2 || comp[i].v < 1 || comp[i].v > 2 || comp[i].tq > 3) {
                    err = "unsupported JPEG sampling";
                    return false;
                }
                hmax = std::max(hmax, comp[i].h);
                vmax = std::max(vmax, comp[i].v);
            }
            have_sof = true;
        } else if (m >= 0xc2 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
            err = "progressive or arithmetic-coded JPEG is not supported";
            return false;
        } else if (m == 0xda) {
            if (!have_sof) {
                err = "scan before frame header";
                return false;
            }
            if (W <= 0 || H <= 0 || (long long)W * H > 40000000LL) {
                err = "absurd JPEG size";
                return false;
            }
            int ns = s[0];
            if (ns != ncomp || s + 1 + ns * 2 > se) {
                err = "only single-scan JPEG is supported";
                return false;
            }
            for (int i = 0; i < ns; ++i) {
                int cid = s[1 + i * 2], tab = s[2 + i * 2];
                int k = -1;
                for (int j = 0; j < ncomp; ++j)
                    if (comp[j].id == cid) k = j;
                if (k < 0) {
                    err = "scan names an unknown component";
                    return false;
                }
                comp[k].td = tab >> 4;
                comp[k].ta = tab & 15;
            }
            int mcux = (W + 8 * hmax - 1) / (8 * hmax), mcuy = (H + 8 * vmax - 1) / (8 * vmax);
            for (int i = 0; i < ncomp; ++i) {
                if (!qt_set[comp[i].tq] || comp[i].td > 3 || comp[i].ta > 3 || !dc[comp[i].td].present || !ac[comp[i].ta].present) {
                    err = "missing table";
                    return false;
                }
                comp[i].bw = mcux * comp[i].h;
                comp[i].bh = mcuy * comp[i].v;
                comp[i].plane.assign((size_t)comp[i].bw * 8 * comp[i].bh * 8, 0);
            }
            BitReader br(se, d + n);
            int count = 0;
            for (int my = 0; my < mcuy; ++my)
                for (int mx = 0; mx < mcux; ++mx) {
                    if (restart && count == restart) {
                        // Realign on the restart marker.
                        br.reset();
                        const unsigned char *q = br.p;
                        while (q + 1 < br.end && !(q[0] == 0xff && q[1] >= 0xd0 && q[1] <= 0xd7)) ++q;
                        if (q + 1 >= br.end) {
                            err = "missing restart marker";
                            return false;
                        }
                        br.p = q + 2;
                        br.hit_marker = false;
                        for (int i = 0; i < ncomp; ++i) comp[i].prev_dc = 0;
                        count = 0;
                    }
                    ++count;
                    for (int ci = 0; ci < ncomp; ++ci) {
                        Comp &c = comp[ci];
                        for (int by = 0; by < c.v; ++by)
                            for (int bx = 0; bx < c.h; ++bx) {
                                double coef[64];
                                std::memset(coef, 0, sizeof coef);
                                int t = decode_symbol(br, dc[c.td]);
                                if (t < 0 || t > 11) {
                                    err = "corrupt JPEG data";
                                    return false;
                                }
                                c.prev_dc += extend(br.bits(t), t);
                                coef[0] = (double)c.prev_dc * qt[c.tq][0];
                                for (int k = 1; k < 64;) {
                                    int rs = decode_symbol(br, ac[c.ta]);
                                    if (rs < 0) {
                                        err = "corrupt JPEG data";
                                        return false;
                                    }
                                    int r = rs >> 4, sz = rs & 15;
                                    if (sz == 0) {
                                        if (r == 15) {
                                            k += 16;
                                            continue;
                                        }
                                        break;
                                    }
                                    k += r;
                                    if (k > 63) {
                                        err = "corrupt JPEG data";
                                        return false;
                                    }
                                    coef[kZigzag[k]] = (double)extend(br.bits(sz), sz) * qt[c.tq][kZigzag[k]];
                                    ++k;
                                }
                                double px[64];
                                idct(coef, px);
                                int stride = c.bw * 8;
                                int x0 = (mx * c.h + bx) * 8, y0 = (my * c.v + by) * 8;
                                for (int y = 0; y < 8; ++y)
                                    for (int x = 0; x < 8; ++x) c.plane[(size_t)(y0 + y) * stride + x0 + x] = clamp8(px[y * 8 + x] + 128.0);
                            }
                    }
                }
            out.w = W;
            out.h = H;
            out.px.resize((size_t)W * H * 3);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    unsigned char *o = &out.px[((size_t)y * W + x) * 3];
                    auto sample = [&](const Comp &c) {
                        int sx = x * c.h / hmax, sy = y * c.v / vmax;
                        return (double)c.plane[(size_t)sy * (c.bw * 8) + sx];
                    };
                    if (ncomp == 1) {
                        o[0] = o[1] = o[2] = (unsigned char)sample(comp[0]);
                    } else {
                        double Yv = sample(comp[0]), cb = sample(comp[1]) - 128.0, cr = sample(comp[2]) - 128.0;
                        o[0] = clamp8(Yv + 1.402 * cr);
                        o[1] = clamp8(Yv - 0.344136 * cb - 0.714136 * cr);
                        o[2] = clamp8(Yv + 1.772 * cb);
                    }
                }
            return true;
        }
        pos += 2 + len;
    }
    err = "no image data in the JPEG";
    return false;
}

Rgb downscale(const Rgb &src, int new_w, int new_h) {
    Rgb o;
    if (src.w <= 0 || src.h <= 0 || new_w <= 0 || new_h <= 0) return o;
    if (new_w >= src.w && new_h >= src.h) return src;
    new_w = std::min(new_w, src.w);
    new_h = std::min(new_h, src.h);
    o.w = new_w;
    o.h = new_h;
    o.px.resize((size_t)new_w * new_h * 3);
    // Area average, separable: each output sample is the mean of the source interval it covers (fractional ends weigh partly).
    struct Span {
        int first, last;
        std::vector<float> w;
    };
    auto spans = [](int in, int outn) {
        std::vector<Span> v((size_t)outn);
        double ratio = (double)in / outn;
        for (int i = 0; i < outn; ++i) {
            double a = i * ratio, b = (i + 1) * ratio;
            int f = (int)std::floor(a), l = std::min(in - 1, (int)std::ceil(b) - 1);
            Span &s = v[(size_t)i];
            s.first = f;
            s.last = std::max(f, l);
            double total = 0;
            for (int k = s.first; k <= s.last; ++k) {
                double w = std::min(b, (double)k + 1) - std::max(a, (double)k);
                if (w < 0) w = 0;
                s.w.push_back((float)w);
                total += w;
            }
            if (total <= 0) {
                s.w.assign(s.w.size(), 1.0f);
                total = (double)s.w.size();
            }
            for (float &w : s.w) w = (float)(w / total);
        }
        return v;
    };
    std::vector<Span> sx = spans(src.w, new_w), sy = spans(src.h, new_h);
    std::vector<float> tmp((size_t)new_w * src.h * 3);
    for (int y = 0; y < src.h; ++y) {
        const unsigned char *row = &src.px[(size_t)y * src.w * 3];
        for (int x = 0; x < new_w; ++x) {
            const Span &s = sx[(size_t)x];
            float a0 = 0, a1 = 0, a2 = 0;
            for (int k = s.first; k <= s.last; ++k) {
                float w = s.w[(size_t)(k - s.first)];
                a0 += w * row[k * 3];
                a1 += w * row[k * 3 + 1];
                a2 += w * row[k * 3 + 2];
            }
            float *t = &tmp[((size_t)y * new_w + x) * 3];
            t[0] = a0;
            t[1] = a1;
            t[2] = a2;
        }
    }
    for (int y = 0; y < new_h; ++y) {
        const Span &s = sy[(size_t)y];
        for (int x = 0; x < new_w; ++x) {
            float a0 = 0, a1 = 0, a2 = 0;
            for (int k = s.first; k <= s.last; ++k) {
                float w = s.w[(size_t)(k - s.first)];
                const float *t = &tmp[((size_t)k * new_w + x) * 3];
                a0 += w * t[0];
                a1 += w * t[1];
                a2 += w * t[2];
            }
            unsigned char *p = &o.px[((size_t)y * new_w + x) * 3];
            p[0] = clamp8(a0);
            p[1] = clamp8(a1);
            p[2] = clamp8(a2);
        }
    }
    return o;
}

}  // namespace imagecap
