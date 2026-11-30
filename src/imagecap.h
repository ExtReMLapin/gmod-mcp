// Images a tool returns (screenshot, screenshot_from, ui_click/ui_key screenshot_after). Pure and game-free:
//  - the size cap: an MCP client drops the whole connection when one message is too big (a full-window PNG once passed 16 MB
//    in base64, Issue #17), so no image over kMaxBase64 characters is ever sent; capture_capped() retries a too-big capture
//    in JPEG at lower quality and answers result_too_large when nothing fits;
//  - the compact default of `screenshot` (Issue #40): a capture without any size option is shrunk to at most kCompactMaxWidth
//    pixels wide and sent as a JPEG at a moderate quality (jpegcodec.cpp: baseline JPEG encoder and decoder, area-average reduction);
//  - crop is done by the game (render.Capture takes a rectangle); scale is done here: a small PNG decoder, a nearest or
//    bilinear enlargement and a PNG encoder (Issue #11, item 8).
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace imagecap {

using json = nlohmann::json;

// The largest base64 payload of one image. The client's limit is 16 MB for a whole message: this leaves room for the rest.
constexpr size_t kMaxBase64 = 8u << 20;
// The largest image in bytes before base64.
constexpr size_t kMaxRaw = kMaxBase64 / 4 * 3;
// Most pixels of an enlarged crop (scale is lowered to stay under it).
constexpr long long kMaxScaledPixels = 4000000;

// True when `raw_bytes` of image data are at most kMaxRaw (their base64 is then at most kMaxBase64).
bool fits(size_t raw_bytes);

// --- Capture with a size cap ---

struct Step {
    std::string format;  // "png" | "jpeg"
    int quality = 90;    // jpeg only
};
// The attempts for a request, best first: the requested format and quality, then JPEG at decreasing quality (90, 70, 50, 30,
// never above the requested quality). A PNG request is followed by JPEG 90; a JPEG request is not retried at the same quality.
std::vector<Step> ladder(const std::string &format, int quality);

// One capture: the tool's result {ok, result, image:{data (base64), mimeType}} or an error {ok:false, error}.
using Attempt = std::function<json(const Step &)>;
// Runs the ladder until an image fits. An error from an attempt is returned as it is. The image of the result that fits is
// returned with result.size_capped = true, result.requested_format and (for a JPEG) result.quality when it is not what was asked for.
// When nothing fits: {ok:false, error:{code:"result_too_large"}} with no image.
json capture_capped(const std::string &format, int quality, const Attempt &attempt);

// The error answered for an image that cannot be sent (code result_too_large).
json too_large_error(size_t base64_bytes);

// --- Pixels ---

struct Rgb {
    int w = 0, h = 0;
    std::vector<unsigned char> px;  // w*h*3, row by row, no padding
};
// An 8-bit non-interlaced PNG (gray, gray+alpha, RGB, RGBA, palette) to RGB. False with `err` otherwise.
bool decode_png(const std::string &bytes, Rgb &out, std::string &err);
// A PNG (deflate with a fixed Huffman code and a 32 KB window).
std::string encode_png(const Rgb &img);
// `factor` >= 1, nearest neighbour or bilinear. The result is round(w*factor) x round(h*factor).
Rgb scale(const Rgb &src, double factor, bool smooth);
// The largest factor <= `factor` for which w*h*factor^2 <= max_pixels (never below 1).
double clamp_scale(int w, int h, double factor, long long max_pixels);

// The enlargement step of `screenshot {scale}`: `out` is a capture result {ok, result, image} whose image is a PNG. The picture is
// decoded, enlarged by `factor` (lowered when the result would pass kMaxScaledPixels, then result.scale_requested says so) and
// encoded again as a PNG (a factor that ends at 1 keeps the capture's own PNG); result.w/h/bytes/format describe the new picture and result.scaled_from the old size. An error
// result (or a picture that still cannot fit) is returned as an error with no image.
json apply_scale(json out, double factor, bool smooth);

// --- The compact default (Issue #40) ---

// A capture asked with none of w, h, crop, scale and full: true gets the compact default; any of them keeps the old behaviour.
constexpr int kCompactMaxWidth = 960;
constexpr int kCompactQuality = 80;
bool wants_compact(const json &args);
struct CompactSize {
    int w = 0, h = 0;
    bool shrunk = false;
};
// The size returned for a native w x h: the same when w <= kCompactMaxWidth (never enlarged), else kCompactMaxWidth wide at the
// same aspect ratio (height rounded, at least 1).
CompactSize compact_size(int w, int h);

// Baseline JPEG (jpegcodec.cpp). encode_jpeg: 4:2:0, quality 1-100 like libjpeg; "" when the picture cannot be encoded.
// decode_jpeg: sequential Huffman, 8 bits, gray or YCbCr, any sampling up to 2x2, restart intervals; false with `err` for anything
// else (progressive, arithmetic, 12 bits, truncated or corrupted data).
std::string encode_jpeg(const Rgb &img, int quality);
bool decode_jpeg(const std::string &bytes, Rgb &out, std::string &err);
// Area-average reduction to new_w x new_h (never enlarges: a larger request returns the picture unchanged).
Rgb downscale(const Rgb &src, int new_w, int new_h);

// The compact step on a capture result {ok, result, image} whose image is a PNG (the render capture): decodes it, shrinks it to
// compact_size, and encodes it as `format` ("jpeg" at `quality`, or "png"). result.w/h/bytes/format describe the picture sent;
// when it was shrunk result.downscaled_from {w, h} and result.note say so and that `full: true` gives the full image. A picture
// that cannot be decoded is returned as it is when it fits (result.note says why), else result_too_large. Errors pass through.
json apply_compact(json out, const std::string &format, int quality);
// The same for a capture whose image is the engine's own JPEG (source engine_jpeg): shrunk and re-encoded only when the picture is
// wider than kCompactMaxWidth; otherwise (or when the JPEG cannot be decoded) it is returned as it is.
json apply_compact_jpeg(json out, int quality);

}  // namespace imagecap
