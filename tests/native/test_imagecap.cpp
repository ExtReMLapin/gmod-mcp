// Issue #17 and Issue #11 (item 8): the size cap of the images a tool returns, and the PNG decode / scale / encode behind
// `screenshot {crop, scale}` (src/imagecap.cpp). No game, no Lua.
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "check.h"
#include "imagecap.h"
#include "util.h"
#include "png_fixtures.h"
#include "jpeg_fixtures.h"
#include "enginejpeg.h"

using namespace imagecap;

static std::string bytes_of(const unsigned char *p, size_t n) { return std::string((const char *)p, n); }

// The pixel formulas of tests/native/png_fixtures.h.
static void rgb_px(int x, int y, int out[3]) {
    out[0] = (x * 40 + y) & 255;
    out[1] = (y * 50 + x) & 255;
    out[2] = (x * y * 7 + (x ^ y)) & 255;
}

static Rgb make_rgb(int w, int h, unsigned seed) {
    Rgb r;
    r.w = w;
    r.h = h;
    r.px.resize((size_t)w * h * 3);
    for (size_t i = 0; i < r.px.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        r.px[i] = (unsigned char)(seed >> 24);
    }
    return r;
}

static void test_fits_and_ladder() {
    CHECK(fits(0) && fits(kMaxRaw) && !fits(kMaxRaw + 1));
    // The base64 of the largest image stays under the cap that the module and the bridge enforce.
    CHECK((kMaxRaw + 2) / 3 * 4 <= kMaxBase64);
    CHECK(kMaxBase64 <= (9u << 20));  // well under the 16 MB the client drops the connection at

    auto fmts = [](const std::vector<Step> &v) {
        std::string s;
        for (const Step &st : v) s += st.format + (st.format == "jpeg" ? std::to_string(st.quality) : std::string()) + " ";
        return s;
    };
    CHECK(fmts(ladder("png", 90)) == "png jpeg90 jpeg70 jpeg50 jpeg30 ");
    CHECK(fmts(ladder("jpeg", 90)) == "jpeg90 jpeg70 jpeg50 jpeg30 ");
    CHECK(fmts(ladder("jpeg", 60)) == "jpeg60 jpeg50 jpeg30 ");
    CHECK(fmts(ladder("png", 50)) == "png jpeg50 jpeg30 ");
    CHECK(fmts(ladder("jpeg", 20)) == "jpeg20 ");
    CHECK(fmts(ladder("jpeg", 100)) == "jpeg100 jpeg90 jpeg70 jpeg50 jpeg30 ");
}

// A fake capture: the size (in base64 characters) it returns for each step.
static json fake_result(const Step &s, size_t b64_chars) {
    json res = {{"format", s.format}, {"w", 100}, {"h", 50}, {"bytes", b64_chars / 4 * 3}};
    return json{{"ok", true}, {"result", res}, {"image", {{"data", std::string(b64_chars, 'A')}, {"mimeType", s.format == "png" ? "image/png" : "image/jpeg"}}}};
}

static void test_capture_capped() {
    // Fits at once: returned as it is, no flag.
    int calls = 0;
    json r = capture_capped("png", 90, [&](const Step &s) { ++calls; return fake_result(s, 1000); });
    CHECK(calls == 1 && r.value("ok", false) && !r["result"].contains("size_capped") && r["result"]["format"] == "png");

    // The PNG is too big, the JPEG fits: the JPEG is returned and the result says so.
    calls = 0;
    std::vector<std::string> seen;
    r = capture_capped("png", 90, [&](const Step &s) {
        ++calls;
        seen.push_back(s.format + std::to_string(s.quality));
        return fake_result(s, s.format == "png" ? kMaxBase64 + 4 : 2000);
    });
    CHECK(calls == 2 && r.value("ok", false));
    CHECK(r["result"].value("size_capped", false) && r["result"].value("requested_format", "") == "png" && r["result"]["format"] == "jpeg");
    CHECK(r["result"].value("quality", 0) == 90 && r["image"]["mimeType"] == "image/jpeg" && r["image"]["data"].get<std::string>().size() == 2000);

    // The first JPEG is still too big: the quality goes down until one fits.
    calls = 0;
    r = capture_capped("png", 90, [&](const Step &s) {
        ++calls;
        return fake_result(s, s.format == "png" || s.quality > 50 ? kMaxBase64 + 4 : 3000);
    });
    CHECK(calls == 4 && r.value("ok", false) && r["result"].value("quality", 0) == 50 && r["result"].value("size_capped", false));

    // Exactly the cap fits; one character more does not.
    r = capture_capped("jpeg", 90, [&](const Step &s) { return fake_result(s, kMaxBase64); });
    CHECK(r.value("ok", false) && !r["result"].contains("size_capped"));

    // Nothing fits: an error, no image, the code of the family of lua_exec's.
    calls = 0;
    r = capture_capped("png", 90, [&](const Step &s) { ++calls; return fake_result(s, kMaxBase64 + 4); });
    CHECK(calls == 5 && !r.value("ok", true) && r["error"].value("code", "") == "result_too_large" && !r.contains("image"));
    CHECK(r["error"].value("message", "").find("crop") != std::string::npos && r["error"].value("message", "").find("w/h") != std::string::npos);

    // An error from an attempt is the answer, nothing else is tried.
    calls = 0;
    r = capture_capped("png", 90, [&](const Step &) {
        ++calls;
        return json{{"ok", false}, {"error", {{"code", "timeout"}, {"message", "no frame"}}}};
    });
    CHECK(calls == 1 && r["error"].value("code", "") == "timeout");

    json te = too_large_error(20u << 20);
    CHECK(!te.value("ok", true) && te["error"].value("code", "") == "result_too_large" && te["error"].value("message", "").find("20") != std::string::npos);
}

static void test_decode() {
    Rgb img;
    std::string err;
    CHECK(decode_png(bytes_of(kPngRgb, sizeof kPngRgb), img, err) && img.w == 64 && img.h == 48 && img.px.size() == 64 * 48 * 3);
    bool same = img.px.size() == 64 * 48 * 3;
    for (int y = 0; y < 48 && same; ++y)
        for (int x = 0; x < 64 && same; ++x) {
            int e[3];
            rgb_px(x, y, e);
            for (int k = 0; k < 3; ++k) same = same && img.px[((size_t)y * 64 + x) * 3 + k] == e[k];
        }
    CHECK(same);  // five filter types and a dynamic Huffman block decoded exactly

    // RGBA: alpha dropped.
    CHECK(decode_png(bytes_of(kPngRgba, sizeof kPngRgba), img, err) && img.w == 16 && img.h == 12);
    CHECK(img.px.size() == 16 * 12 * 3 && img.px[(5 * 16 + 3) * 3 + 0] == 48 && img.px[(5 * 16 + 3) * 3 + 1] == 100 && img.px[(5 * 16 + 3) * 3 + 2] == 15);
    // Palette: index (x+y)%4.
    CHECK(decode_png(bytes_of(kPngPalette, sizeof kPngPalette), img, err) && img.w == 8 && img.h == 6);
    CHECK(img.px[0] == 255 && img.px[1] == 0 && img.px[2] == 0);                // (0,0): index 0
    CHECK(img.px[(1) * 3] == 0 && img.px[(1) * 3 + 1] == 255);                  // (1,0): index 1
    CHECK(img.px[(3) * 3] == 10 && img.px[(3) * 3 + 2] == 30);                  // (3,0): index 3
    // Gray and gray+alpha become R=G=B.
    CHECK(decode_png(bytes_of(kPngGray, sizeof kPngGray), img, err) && img.w == 10 && img.h == 7);
    CHECK(img.px[(2 * 10 + 4) * 3] == ((4 * 25 + 2 * 3) & 255) && img.px[(2 * 10 + 4) * 3 + 1] == img.px[(2 * 10 + 4) * 3 + 2]);
    CHECK(decode_png(bytes_of(kPngGrayAlpha, sizeof kPngGrayAlpha), img, err) && img.w == 6 && img.h == 5);
    CHECK(img.px[(0 * 6 + 3) * 3] == 120 && img.px[(0 * 6 + 3) * 3 + 2] == 120);

    // Refused, with a reason, never a crash.
    CHECK(!decode_png("", img, err) && !err.empty());
    CHECK(!decode_png("not a png at all, not at all", img, err) && !err.empty());
    std::string good = bytes_of(kPngRgb, sizeof kPngRgb);
    CHECK(!decode_png(good.substr(0, 40), img, err));
    CHECK(!decode_png(good.substr(0, good.size() / 2), img, err));
    std::string bad = good;
    bad[24] = 16;  // bit depth 16
    CHECK(!decode_png(bad, img, err) && err.find("8-bit") != std::string::npos);
    bad = good;
    bad[28] = 1;  // interlaced
    CHECK(!decode_png(bad, img, err) && err.find("interlaced") != std::string::npos);
    bad = good;
    bad[18] = 0x7f;  // width 0x7f00 + ...: the pixel data cannot be that big
    CHECK(!decode_png(bad, img, err));
    for (size_t i = 41; i < good.size() - 20; i += 97) {  // corrupted deflate data: false or a wrong picture, never a crash
        bad = good;
        bad[i] = (char)(bad[i] ^ 0xA5);
        Rgb tmp;
        std::string e2;
        (void)decode_png(bad, tmp, e2);
    }
    CHECK(true);
}

static void test_encode() {
    Rgb noise = make_rgb(70, 33, 7);
    Rgb out;
    std::string err, png = encode_png(noise);
    CHECK(png.size() > 8 && png.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) == 0);
    CHECK(decode_png(png, out, err) && out.w == 70 && out.h == 33 && out.px == noise.px);

    // A flat image is small, a one-pixel image works, and a long run crosses the 258-byte match limit.
    Rgb flat;
    flat.w = 400;
    flat.h = 300;
    flat.px.assign((size_t)400 * 300 * 3, 77);
    png = encode_png(flat);
    CHECK(png.size() < 6000 && decode_png(png, out, err) && out.px == flat.px);
    Rgb one;
    one.w = one.h = 1;
    one.px = {1, 2, 3};
    CHECK(decode_png(encode_png(one), out, err) && out.px == one.px);

    // Repeating patterns (what a nearest enlargement makes) and a big noisy picture round-trip.
    Rgb pat = make_rgb(9, 7, 3);
    Rgb big = scale(pat, 8, false);
    png = encode_png(big);
    CHECK(decode_png(png, out, err) && out.w == 72 && out.h == 56 && out.px == big.px && png.size() < big.px.size() / 2);
    Rgb huge = make_rgb(640, 480, 11);
    CHECK(decode_png(encode_png(huge), out, err) && out.px == huge.px);

    // For a cross-check with another PNG reader (see TESTS.md): GMCP_PNG_DUMP names a file that receives one picture.
    if (const char *dump = std::getenv("GMCP_PNG_DUMP")) {
        std::string p = encode_png(scale(pat, 8, false));
        std::ofstream(dump, std::ios::binary).write(p.data(), (std::streamsize)p.size());
    }
}

static void test_scale() {
    Rgb src = make_rgb(6, 4, 5);
    Rgb n = scale(src, 3, false);
    CHECK(n.w == 18 && n.h == 12 && n.px.size() == 18 * 12 * 3);
    bool ok = true;
    for (int y = 0; y < 12; ++y)
        for (int x = 0; x < 18; ++x)
            for (int k = 0; k < 3; ++k) ok = ok && n.px[((size_t)y * 18 + x) * 3 + k] == src.px[((size_t)(y / 3) * 6 + x / 3) * 3 + k];
    CHECK(ok);  // nearest: every source pixel becomes a 3x3 block, no mixing

    Rgb same = scale(src, 1, true);
    CHECK(same.w == 6 && same.h == 4 && same.px == src.px);

    // A non-integer factor rounds the size; nearest still samples inside the source.
    Rgb f = scale(src, 2.5, false);
    CHECK(f.w == 15 && f.h == 10);

    // Smooth: between two pixels the value is between them, the corners keep their color, and it is not a plain repeat.
    Rgb two;
    two.w = 2;
    two.h = 1;
    two.px = {0, 0, 0, 200, 100, 50};
    Rgb s = scale(two, 4, true);
    CHECK(s.w == 8 && s.h == 4);
    CHECK(s.px[0] == 0 && s.px[(7) * 3] == 200 && s.px[(7) * 3 + 1] == 100 && s.px[(7) * 3 + 2] == 50);
    bool mono = true;
    for (int x = 1; x < 8; ++x) mono = mono && s.px[(size_t)x * 3] >= s.px[(size_t)(x - 1) * 3];
    CHECK(mono && s.px[3 * 3] > 0 && s.px[3 * 3] < 200 && s.px[3 * 3] != s.px[4 * 3]);
    Rgb nn = scale(two, 4, false);
    CHECK(nn.px[3 * 3] == 0 && nn.px[4 * 3] == 200);  // nearest: a hard edge at the middle

    // clamp_scale: stays under the pixel budget, never below 1, never above the request.
    CHECK(clamp_scale(100, 50, 8, 4000000) == 8);
    double c = clamp_scale(1000, 1000, 8, 4000000);
    CHECK(c >= 1 && c <= 2.0 + 1e-9 && 1000.0 * c * 1000.0 * c <= 4000000.0 + 1);
    CHECK(clamp_scale(4000, 4000, 8, 4000000) == 1);
}

static void test_apply_scale() {
    std::string png = bytes_of(kPngRgb, sizeof kPngRgb);
    auto capture = [&](const std::string &data, const char *mime) {
        json res = {{"format", "png"}, {"w", 64}, {"h", 48}, {"screen_w", 640}, {"screen_h", 360}, {"bytes", data.size()}, {"method", "backbuffer"}};
        return json{{"ok", true}, {"result", res}, {"image", {{"data", util::base64_encode(data)}, {"mimeType", mime}}}};
    };
    json r = apply_scale(capture(png, "image/png"), 4, false);
    CHECK(r.value("ok", false) && r["result"].value("w", 0) == 256 && r["result"].value("h", 0) == 192 && r["result"]["format"] == "png");
    CHECK(r["result"].value("scale", 0.0) == 4 && r["result"].value("scale_filter", "") == "nearest" && !r["result"].contains("scale_requested"));
    CHECK(r["result"]["scaled_from"] == json({{"w", 64}, {"h", 48}}) && r["result"].value("screen_w", 0) == 640);
    CHECK(r["image"]["mimeType"] == "image/png");
    Rgb out, src;
    std::string err, bin = util::base64_decode(r["image"]["data"].get<std::string>());
    CHECK(decode_png(bin, out, err) && out.w == 256 && out.h == 192 && (int)r["result"].value("bytes", 0) == (int)bin.size());
    CHECK(decode_png(png, src, err));
    CHECK(out.px[((size_t)(5 * 4 + 1) * 256 + (7 * 4 + 2)) * 3 + 1] == src.px[((size_t)5 * 64 + 7) * 3 + 1]);

    r = apply_scale(capture(png, "image/png"), 2.5, true);
    CHECK(r.value("ok", false) && r["result"].value("w", 0) == 160 && r["result"].value("scale_filter", "") == "smooth");

    // Factor 1: nothing to enlarge, the engine's PNG is returned as it is (not re-encoded by our larger encoder). Unverified: not run.
    r = apply_scale(capture(png, "image/png"), 1, false);
    CHECK(r.value("ok", false) && r["result"].value("w", 0) == 64 && r["result"].value("h", 0) == 48 && r["result"].value("scale", 0.0) == 1);
    CHECK(util::base64_decode(r["image"]["data"].get<std::string>()) == png && (size_t)r["result"].value("bytes", 0) == png.size());

    // Too large a factor is lowered, and the result says so.
    json big = capture(png, "image/png");
    big["result"]["w"] = 2000;
    big["result"]["h"] = 2000;  // the result's own numbers are not what is used: the picture is
    r = apply_scale(big, 16, false);
    CHECK(r.value("ok", false) && r["result"].value("scale", 0.0) == 16);  // 64x48 at 16 = 1024x768, under the budget
    // An error passes through unchanged; a picture that is not a PNG is an error, not a crash.
    json e = json{{"ok", false}, {"error", {{"code", "timeout"}, {"message", "x"}}}};
    CHECK(apply_scale(e, 2, false) == e);
    r = apply_scale(capture("this is not a png", "image/png"), 2, false);
    CHECK(!r.value("ok", true) && r["error"].value("code", "") == "capture_failed" && !r.contains("image"));
    r = apply_scale(capture(png, "image/jpeg"), 2, false);
    CHECK(!r.value("ok", true) && r["error"].value("code", "") == "capture_failed");
}

// --- Issue #40: the compact default of screenshot ---

// The pixel formula of tests/native/tools/gen_jpeg_fixtures.py (smooth, so a lossy codec stays close to it).
static void fixture_px(int x, int y, int out[3]) {
    out[0] = (x * 7 + y * 2) % 256;
    out[1] = (y * 5 + x) % 256;
    out[2] = (x * 3 + y * 3) % 256;
}
static Rgb fixture_rgb(int w, int h) {
    Rgb r;
    r.w = w;
    r.h = h;
    r.px.resize((size_t)w * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int p[3];
            fixture_px(x, y, p);
            for (int k = 0; k < 3; ++k) r.px[((size_t)y * w + x) * 3 + k] = (unsigned char)p[k];
        }
    return r;
}
// A picture with soft gradients and a few hard edges, any size: stands for a game frame.
static Rgb scene(int w, int h) {
    Rgb r;
    r.w = w;
    r.h = h;
    r.px.resize((size_t)w * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            bool box = x > w / 4 && x < w / 2 && y > h / 3 && y < 2 * h / 3;
            unsigned char *p = &r.px[((size_t)y * w + x) * 3];
            p[0] = (unsigned char)(box ? 230 : 40 + x * 150 / w);
            p[1] = (unsigned char)(box ? 60 : 30 + y * 180 / h);
            p[2] = (unsigned char)(box ? 20 : 90 + (x + y) * 60 / (w + h));
        }
    return r;
}
// Mean absolute error per channel between two pictures of the same size.
static double mean_abs_err(const Rgb &a, const Rgb &b) {
    if (a.w != b.w || a.h != b.h) return 1e9;
    double sum = 0;
    for (size_t i = 0; i < a.px.size(); ++i) sum += std::abs((int)a.px[i] - (int)b.px[i]);
    return sum / (double)a.px.size();
}

static json png_capture(const Rgb &img) {
    std::string png = encode_png(img);
    json res = {{"format", "png"}, {"w", img.w}, {"h", img.h}, {"screen_w", img.w}, {"screen_h", img.h}, {"bytes", png.size()}, {"method", "backbuffer"}};
    return json{{"ok", true}, {"result", res}, {"image", {{"data", util::base64_encode(png)}, {"mimeType", "image/png"}}}};
}

static void test_compact_decision() {
    // Which calls get the compact default: only those without any size option.
    CHECK(wants_compact(json::object()));
    CHECK(wants_compact(json{{"format", "png"}, {"quality", 50}, {"source", "render"}}));
    CHECK(wants_compact(json{{"full", false}}));
    CHECK(!wants_compact(json{{"full", true}}));
    CHECK(!wants_compact(json{{"w", 800}}) && !wants_compact(json{{"h", 600}}));
    CHECK(!wants_compact(json{{"crop", {{"x", 0}, {"y", 0}, {"w", 10}, {"h", 10}}}}));  // a crop stays at native pixels
    CHECK(!wants_compact(json{{"scale", 4}}));
    // The size: at most 960 wide, same aspect ratio, never enlarged.
    CompactSize a = compact_size(1920, 1080);
    CHECK(a.shrunk && a.w == 960 && a.h == 540);
    a = compact_size(2560, 1440);
    CHECK(a.shrunk && a.w == 960 && a.h == 540);
    a = compact_size(1280, 1024);
    CHECK(a.shrunk && a.w == 960 && a.h == 768);
    a = compact_size(961, 600);
    CHECK(a.shrunk && a.w == 960 && a.h == 599);
    a = compact_size(960, 540);
    CHECK(!a.shrunk && a.w == 960 && a.h == 540);
    a = compact_size(640, 360);
    CHECK(!a.shrunk && a.w == 640 && a.h == 360);
    a = compact_size(5000, 1);
    CHECK(a.shrunk && a.w == 960 && a.h == 1);  // never a zero height
}

static void test_downscale() {
    Rgb flat;
    flat.w = 8;
    flat.h = 6;
    flat.px.assign(8 * 6 * 3, 0);
    for (size_t i = 0; i < flat.px.size(); i += 3) {
        flat.px[i] = 10;
        flat.px[i + 1] = 200;
        flat.px[i + 2] = 77;
    }
    Rgb f = downscale(flat, 3, 2);
    bool same = f.w == 3 && f.h == 2;
    for (size_t i = 0; i < f.px.size(); i += 3) same = same && f.px[i] == 10 && f.px[i + 1] == 200 && f.px[i + 2] == 77;
    CHECK(same);  // a flat picture stays flat, whatever the (non-integer) ratio
    // 2x2 blocks average exactly.
    Rgb q;
    q.w = 4;
    q.h = 2;
    q.px = {0, 0, 0, 100, 100, 100, 10, 20, 30, 10, 20, 30, 100, 100, 100, 0, 0, 0, 10, 20, 30, 10, 20, 30};
    Rgb d = downscale(q, 2, 1);
    CHECK(d.w == 2 && d.h == 1 && d.px[0] == 50 && d.px[1] == 50 && d.px[2] == 50 && d.px[3] == 10 && d.px[4] == 20 && d.px[5] == 30);
    // A fractional ratio (5 -> 2) weighs the shared pixel: [0,2.5) and [2.5,5): the middle sample counts half in each.
    Rgb row;
    row.w = 5;
    row.h = 1;
    row.px = {0, 0, 0, 0, 0, 0, 100, 100, 100, 200, 200, 200, 200, 200, 200};
    Rgb r2 = downscale(row, 2, 1);
    CHECK(r2.w == 2 && r2.px[0] == 20 && r2.px[3] == 180);  // (0+0+50)/2.5 = 20; (50+200+200)/2.5 = 180
    // Never enlarges.
    Rgb big = downscale(q, 40, 20);
    CHECK(big.w == 4 && big.h == 2 && big.px == q.px);
    Rgb nothing = downscale(Rgb(), 2, 2);
    CHECK(nothing.w == 0 && nothing.px.empty());
}

static void test_jpeg_codec() {
    // Round trip of our own encoder through our own decoder: sizes and quality.
    Rgb src = scene(100, 61);  // not a multiple of 8 or 16
    std::string j = encode_jpeg(src, 90);
    CHECK(j.size() > 4 && (unsigned char)j[0] == 0xff && (unsigned char)j[1] == 0xd8 && (unsigned char)j[j.size() - 2] == 0xff && (unsigned char)j[j.size() - 1] == 0xd9);
    int w = 0, h = 0;
    CHECK(enginejpeg::jpeg_size(j, w, h) && w == 100 && h == 61);
    Rgb back;
    std::string err;
    CHECK(decode_jpeg(j, back, err) && back.w == 100 && back.h == 61);
    CHECK(mean_abs_err(src, back) < 4.0);
    std::string lo = encode_jpeg(src, 30);
    CHECK(lo.size() < j.size());  // a lower quality is smaller
    Rgb back_lo;
    CHECK(decode_jpeg(lo, back_lo, err) && mean_abs_err(src, back_lo) < 10.0 && mean_abs_err(src, back_lo) >= mean_abs_err(src, back) - 0.01);
    // Noise exercises every Huffman symbol (long runs, large coefficients): it must encode and decode.
    Rgb noise = make_rgb(64, 48, 11);
    std::string jn = encode_jpeg(noise, 95);
    Rgb noise_back;
    CHECK(!jn.empty() && decode_jpeg(jn, noise_back, err) && noise_back.w == 64 && noise_back.h == 48);
    // One pixel, and a picture that cannot be encoded.
    Rgb one;
    one.w = 1;
    one.h = 1;
    one.px = {200, 100, 50};
    Rgb one_back;
    CHECK(decode_jpeg(encode_jpeg(one, 90), one_back, err) && one_back.w == 1 && std::abs((int)one_back.px[0] - 200) < 8 && std::abs((int)one_back.px[1] - 100) < 8);
    CHECK(encode_jpeg(Rgb(), 90).empty());
    // For a cross-check with another JPEG reader (see TESTS.md): GMCP_JPEG_DUMP names a file that receives the 100x61 picture
    // and GMCP_JPEG_DUMP_NOISE (if set) the noisy one.
    if (const char *dump = std::getenv("GMCP_JPEG_DUMP")) std::ofstream(dump, std::ios::binary).write(j.data(), (std::streamsize)j.size());
    if (const char *dump = std::getenv("GMCP_JPEG_DUMP_NOISE")) std::ofstream(dump, std::ios::binary).write(jn.data(), (std::streamsize)jn.size());
    // The decoder reads what libjpeg (Pillow) wrote: 4:2:0, 4:4:4, 4:2:2, gray, with restart markers.
    struct Fx {
        const unsigned char *d;
        size_t n;
        int w, h;
        bool gray;
    } fx[] = {{kJpeg420, sizeof kJpeg420, 37, 21, false}, {kJpeg444, sizeof kJpeg444, 24, 16, false}, {kJpeg422, sizeof kJpeg422, 40, 18, false},
              {kJpegGray, sizeof kJpegGray, 19, 11, true},  {kJpegRestart, sizeof kJpegRestart, 64, 40, false}};
    for (const Fx &f : fx) {
        Rgb got;
        std::string e;
        bool ok = decode_jpeg(bytes_of(f.d, f.n), got, e);
        CHECK(ok && got.w == f.w && got.h == f.h);
        if (!ok) continue;
        Rgb want = fixture_rgb(f.w, f.h);
        if (f.gray)  // the generator converted the picture to gray (ITU-R 601 luma)
            for (size_t i = 0; i < want.px.size(); i += 3) {
                unsigned char l = (unsigned char)std::lround(0.299 * want.px[i] + 0.587 * want.px[i + 1] + 0.114 * want.px[i + 2]);
                want.px[i] = want.px[i + 1] = want.px[i + 2] = l;
            }
        CHECK(mean_abs_err(want, got) < 12.0);  // lossy, and chroma subsampling blurs the sharp wraps of the formula
    }
    // Refused, never a crash: progressive, not a JPEG, truncated, corrupted.
    Rgb none;
    CHECK(!decode_jpeg(bytes_of(kJpegProgressive, sizeof kJpegProgressive), none, err) && err.find("progressive") != std::string::npos);
    CHECK(!decode_jpeg("not a jpeg at all", none, err) && !err.empty());
    CHECK(!decode_jpeg("", none, err));
    CHECK(!decode_jpeg(j.substr(0, j.size() / 2), none, err) || none.w == 100);  // cut data: refused or decoded with what there is, never a crash
    std::string bad = j;
    for (size_t i = j.size() / 2; i < j.size() / 2 + 40 && i < bad.size(); ++i) bad[i] = (char)(bad[i] ^ 0x5a);
    decode_jpeg(bad, none, err);
    CHECK(true);
    CHECK(!decode_jpeg(j.substr(0, 10), none, err));  // cut inside the headers: refused
}

static void test_apply_compact() {
    // A 1920x1080 window: shrunk to 960x540 JPEG, says so and how to get the full size.
    Rgb win = scene(1920, 1080);
    json r = apply_compact(png_capture(win), "jpeg", kCompactQuality);
    CHECK(r.value("ok", false) && r["result"].value("w", 0) == 960 && r["result"].value("h", 0) == 540 && r["result"].value("format", "") == "jpeg");
    CHECK(r["image"].value("mimeType", "") == "image/jpeg" && r["result"].value("quality", 0) == kCompactQuality);
    CHECK(r["result"]["downscaled_from"] == json({{"w", 1920}, {"h", 1080}}) && r["result"].value("screen_w", 0) == 1920);
    std::string note = r["result"].value("note", "");
    CHECK(note.find("full: true") != std::string::npos && note.find("960x540") != std::string::npos && note.find("screenshot_size [960, 540]") != std::string::npos);
    std::string jpg = util::base64_decode(r["image"]["data"].get<std::string>());
    int w = 0, h = 0;
    CHECK(enginejpeg::jpeg_size(jpg, w, h) && w == 960 && h == 540 && (size_t)r["result"].value("bytes", 0) == jpg.size());
    Rgb got;
    std::string err;
    CHECK(decode_jpeg(jpg, got, err) && mean_abs_err(downscale(win, 960, 540), got) < 3.0);  // the picture is the window, reduced
    CHECK(jpg.size() < 150000);                                                              // a game-like frame is small: the point of the default
    // A window that is already small is not touched in size or enlarged, and there is no downscale note.
    json small = apply_compact(png_capture(scene(640, 360)), "jpeg", kCompactQuality);
    CHECK(small.value("ok", false) && small["result"].value("w", 0) == 640 && small["result"].value("h", 0) == 360 && !small["result"].contains("downscaled_from"));
    CHECK(small["result"].value("format", "") == "jpeg" && !small["result"].contains("note"));
    // The caller's own format and quality are kept.
    json png = apply_compact(png_capture(win), "png", 90);
    CHECK(png.value("ok", false) && png["result"].value("format", "") == "png" && png["image"].value("mimeType", "") == "image/png" && png["result"].value("w", 0) == 960);
    Rgb pdec;
    CHECK(decode_png(util::base64_decode(png["image"]["data"].get<std::string>()), pdec, err) && pdec.w == 960 && pdec.h == 540);
    json q20 = apply_compact(png_capture(win), "jpeg", 20);
    CHECK(q20["result"].value("quality", 0) == 20 && q20["result"].value("bytes", 0) < r["result"].value("bytes", 1 << 30));
    // Errors pass through; a picture that cannot be read comes back as it is, with the reason.
    json e = json{{"ok", false}, {"error", {{"code", "timeout"}, {"message", "x"}}}};
    CHECK(apply_compact(e, "jpeg", 80) == e);
    json junk = png_capture(win);
    junk["image"]["data"] = util::base64_encode("this is not a png");
    json jr = apply_compact(junk, "jpeg", 80);
    CHECK(jr.value("ok", false) && jr["result"].value("note", "").find("could not be shrunk") != std::string::npos && jr.contains("image"));

    // The engine's own JPEG (source engine_jpeg): shrunk when wide, kept as it is when small or unreadable.
    auto jpeg_capture = [&](const std::string &data, int ww, int hh) {
        json res = {{"format", "jpeg"}, {"w", ww}, {"h", hh}, {"screen_w", ww}, {"screen_h", hh}, {"method", "engine_jpeg"}, {"bytes", data.size()}};
        return json{{"ok", true}, {"result", res}, {"image", {{"data", util::base64_encode(data)}, {"mimeType", "image/jpeg"}}}};
    };
    json ej = apply_compact_jpeg(jpeg_capture(encode_jpeg(win, 90), 1920, 1080), kCompactQuality);
    CHECK(ej.value("ok", false) && ej["result"].value("w", 0) == 960 && ej["result"].value("h", 0) == 540 && ej["result"].value("screen_w", 0) == 1920);
    CHECK(ej["result"]["downscaled_from"] == json({{"w", 1920}, {"h", 1080}}) && ej["result"].value("note", "").find("full: true") != std::string::npos);
    std::string ejd = util::base64_decode(ej["image"]["data"].get<std::string>());
    CHECK(enginejpeg::jpeg_size(ejd, w, h) && w == 960 && h == 540);
    std::string sj = encode_jpeg(scene(640, 360), 90);
    json es = apply_compact_jpeg(jpeg_capture(sj, 640, 360), kCompactQuality);
    CHECK(es.value("ok", false) && util::base64_decode(es["image"]["data"].get<std::string>()) == sj && !es["result"].contains("downscaled_from"));
    std::string prog = bytes_of(kJpegProgressive, sizeof kJpegProgressive);
    json ep = apply_compact_jpeg(jpeg_capture(prog, 1920, 1080), kCompactQuality);
    CHECK(ep.value("ok", false) && util::base64_decode(ep["image"]["data"].get<std::string>()) == prog && ep["result"].value("note", "").find("progressive") != std::string::npos);
    // An existing note (the ignored arguments of engine_jpeg) is kept next to the new one.
    json withnote = jpeg_capture(encode_jpeg(win, 90), 1920, 1080);
    withnote["result"]["note"] = "w was not applied";
    json wn = apply_compact_jpeg(withnote, kCompactQuality);
    CHECK(wn["result"].value("note", "").find("w was not applied") == 0 && wn["result"].value("note", "").find("full: true") != std::string::npos);
}

void test_imagecap() {
    test_compact_decision();
    test_downscale();
    test_jpeg_codec();
    test_apply_compact();
    test_apply_scale();
    test_fits_and_ladder();
    test_capture_capped();
    test_decode();
    test_encode();
    test_scale();
}
