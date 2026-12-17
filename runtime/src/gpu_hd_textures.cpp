#include "gpu_hd_textures.h"
#include "gpu_gl_renderer.h"
#include "hd_texture_pack.h"
#include "duckstation_texture_pack.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace {
constexpr size_t kVramWords = 1024u * 512u;
constexpr size_t kCompositionBudget = 160u * 1024u * 1024u;
constexpr size_t kCompositionCount = 128;
/* Composing stops for this frame-sized window after this much work; the draws that wait show the native picture. */
constexpr std::chrono::microseconds kComposeWindow{16000}, kComposeWork{3000};
constexpr uint32_t kCompositionDimension = 8192;
constexpr size_t kMaxParts = 64;
struct Composition {
    std::vector<uint64_t> signature;
    std::vector<uint8_t> rgba;
    uint32_t width = 0, height = 0, source_width = 0, source_height = 0;
    int origin_u = 0, origin_v = 0;
    uint64_t cache_key = 0, last_use = 0;
};
struct Session {
    std::string root;
    HdTexturePack* beetle = nullptr;
    DuckTexturePack* duck = nullptr;
    bool replacements = false;
    bool dump = false;
    bool dump_failed = false;
    bool copy_pending = false;
    std::vector<std::shared_ptr<Composition>> compositions;
    size_t composition_bytes = 0;
    uint64_t composition_clock = 0;
    /* Which composition an unchanged page gave last, so that its hash is not taken for every draw. */
    struct PageComposition { uint64_t stamp; bool whole_page; std::shared_ptr<Composition> composition; };
    std::deque<PageComposition> page_compositions;
    std::chrono::steady_clock::time_point compose_window{};
    std::chrono::steady_clock::duration compose_work{};
    std::string dump_error;
    std::deque<std::string> diagnostics;
    GpuHdTextureDiag diag{};
    /* Diagnostic surface: the pack's keys, snapshotted at configure time, and
     * one record per distinct page that missed (see GpuHdTextureMissDiag). */
    std::vector<HdTexturePackKey> keys;
    std::vector<GpuHdTextureMissDiag> misses;
    struct MissProbe { uint16_t page_x, page_y; uint8_t depth; uint64_t draws; };
    std::vector<MissProbe> probes;
    ~Session() { hd_texture_pack_destroy(beetle); duck_texture_pack_destroy(duck); }
};
struct Lease {
    HdTexturePixels beetle{};
    DuckTexturePixels duck{};
    std::shared_ptr<Composition> composition;
    ~Lease() { hd_texture_pixels_release(&beetle); duck_texture_pixels_release(&duck); }
};
std::unique_ptr<Session> session;
const uint16_t* native_vram = nullptr;
uint64_t generation = 1;
uint64_t composition_serial = 0;

struct DecodedParts {
    std::array<DuckTexturePixels, kMaxParts> pixels{};
    ~DecodedParts() { for (auto& pixel : pixels) duck_texture_pixels_release(&pixel); }
};

void fail(char* error, size_t capacity, const char* message) {
    if (error && capacity) std::snprintf(error, capacity, "%s", message);
}
bool is_beetle_root(const std::filesystem::path& root) {
    std::error_code error;
    if (std::filesystem::exists(root / "Hashes.ini", error)) return true;
    if (std::filesystem::exists(root.parent_path() / "Hashes.ini", error)) return true;
    const auto name = root.filename().u8string();
    const std::string suffix = "-texture-replacements";
    return name.size() >= suffix.size() &&
           name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}
int window_coord(int value, int mask, int offset) {
    return (value & ~(mask * 8)) | ((offset & mask) * 8);
}
bool make_query(uint16_t texpage, uint16_t cx, uint16_t cy, const int limits[4],
                uint32_t window, HdTextureDrawQuery& query) {
    if (!native_vram || !limits || ((texpage >> 7) & 3u) == 3u) return false;
    if (limits[0] < 0 || limits[1] < 0 || limits[2] > 255 || limits[3] > 255 ||
        limits[0] > limits[2] || limits[1] > limits[3]) return false;
    int first[2] = {255,255}, last[2] = {0,0};
    for (int axis = 0; axis < 2; ++axis) {
        int mask = (window >> (axis * 5)) & 31;
        int offset = (window >> (10 + axis * 5)) & 31;
        for (int p = limits[axis]; p <= limits[axis + 2]; ++p) {
            const int mapped = window_coord(p, mask, offset);
            first[axis] = std::min(first[axis], mapped);
            last[axis] = std::max(last[axis], mapped);
        }
    }
    query = {};
    query.page_x = (texpage & 15u) * 64u;
    query.page_y = ((texpage >> 4) & 1u) * 256u;
    query.depth = (texpage >> 7) & 3u;
    query.u_first = static_cast<uint8_t>(first[0]);
    query.u_last = static_cast<uint8_t>(last[0]);
    query.v_first = static_cast<uint8_t>(first[1]);
    query.v_last = static_cast<uint8_t>(last[1]);
    query.clut_x = cx; query.clut_y = cy;
    query.vram = native_vram; query.vram_word_count = kVramWords;
    return true;
}
uint8_t replacement_class(const uint8_t* pixel, bool semi) {
    if (!semi) return pixel[3] >= 128 ? 255 : 0;
    if (!(pixel[0] | pixel[1] | pixel[2] | pixel[3])) return 0;
    if (pixel[3] <= 242) return 128;
    return (pixel[0] | pixel[1] | pixel[2]) ? 255 : 0;
}
void replacement_pixel(const DuckTexturePixels& image, bool semi, bool linear,
                       double x, double y, uint8_t* output) {
    const int nx = std::clamp(static_cast<int>(std::floor(x)), 0, static_cast<int>(image.width) - 1);
    const int ny = std::clamp(static_cast<int>(std::floor(y)), 0, static_cast<int>(image.height) - 1);
    const uint8_t* nearest = image.rgba + static_cast<size_t>(ny) * image.stride + nx * 4;
    const uint8_t alpha = replacement_class(nearest, semi);
    output[3] = alpha;
    if (!alpha) { output[0] = output[1] = output[2] = 0; return; }
    if (!linear) { std::memcpy(output, nearest, 3); return; }
    /* Scaling filters colors within the nearest PSX class. Alpha class is
     * discrete: mixing cutout/STP/opaque would alter the primitive's blend. */
    x -= 0.5; y -= 0.5;
    const int bx = static_cast<int>(std::floor(x)), by = static_cast<int>(std::floor(y));
    const double fx = x - bx, fy = y - by;
    double sum[3]{}, weight = 0;
    for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
        const int px = std::clamp(bx + dx, 0, static_cast<int>(image.width) - 1);
        const int py = std::clamp(by + dy, 0, static_cast<int>(image.height) - 1);
        const uint8_t* pixel = image.rgba + static_cast<size_t>(py) * image.stride + px * 4;
        if (replacement_class(pixel, semi) != alpha) continue;
        const double w = (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy);
        for (int channel = 0; channel < 3; ++channel) sum[channel] += pixel[channel] * w;
        weight += w;
    }
    for (int channel = 0; channel < 3; ++channel)
        output[channel] = weight > 0 ? static_cast<uint8_t>(std::clamp(sum[channel] / weight + 0.5, 0.0, 255.0)) : nearest[channel];
}
void native_pixel(const HdTextureDrawQuery& query, const std::array<uint16_t,256>& palette,
                  int u, int v, uint8_t* output) {
    const unsigned per_word = 4u >> query.depth;
    uint16_t word = query.vram[(query.page_y + v) * 1024u + query.page_x + u / per_word];
    if (query.depth == HD_TEXTURE_DEPTH_4BPP) word = palette[(word >> ((u & 3) * 4)) & 15];
    else if (query.depth == HD_TEXTURE_DEPTH_8BPP) word = palette[(word >> ((u & 1) * 8)) & 255];
    output[0] = static_cast<uint8_t>(((word & 31u) * 255u + 15u) / 31u);
    output[1] = static_cast<uint8_t>((((word >> 5) & 31u) * 255u + 15u) / 31u);
    output[2] = static_cast<uint8_t>((((word >> 10) & 31u) * 255u + 15u) / 31u);
    output[3] = !word ? 0 : (word & 0x8000u) ? 128 : 255;
}
/* Nearest enlargement of the native pixels of query to width x height. */
void fill_native(const HdTextureDrawQuery& query, const std::array<uint16_t,256>& palette,
                 uint32_t width, uint32_t height, uint8_t* rgba) {
    const uint32_t native_width = query.u_last - query.u_first + 1, native_height = query.v_last - query.v_first + 1;
    const size_t stride = static_cast<size_t>(width) * 4;
    uint32_t drawn_row = UINT32_MAX;
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = rgba + y * stride;
        const uint32_t native_row = static_cast<uint32_t>((static_cast<uint64_t>(y) * 2 + 1) * native_height / (height * 2u));
        if (native_row == drawn_row) { std::memcpy(row, row - stride, stride); continue; }
        drawn_row = native_row;
        uint32_t drawn_column = UINT32_MAX;
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t column = static_cast<uint32_t>((static_cast<uint64_t>(x) * 2 + 1) * native_width / (width * 2u));
            if (column == drawn_column) std::memcpy(row + x * 4, row + x * 4 - 4, 4);
            else native_pixel(query, palette, query.u_first + column, query.v_first + native_row, row + x * 4);
            drawn_column = column;
        }
    }
}
/* Draws one replacement over its part of the composition. */
void fill_replacement(const HdTextureDrawQuery& query, const DuckTextureMatch& match, const DuckTexturePixels& image,
                      bool linear, uint32_t width, uint32_t height, uint8_t* rgba) {
    const uint32_t native_width = query.u_last - query.u_first + 1, native_height = query.v_last - query.v_first + 1;
    const double to_x = static_cast<double>(width) / native_width, to_y = static_cast<double>(height) / native_height;
    const int x0 = std::clamp(static_cast<int>(std::floor((match.clip_u - query.u_first) * to_x)), 0, static_cast<int>(width));
    const int y0 = std::clamp(static_cast<int>(std::floor((match.clip_v - query.v_first) * to_y)), 0, static_cast<int>(height));
    const int x1 = std::clamp(static_cast<int>(std::ceil((match.clip_u + match.clip_width - query.u_first) * to_x)), 0, static_cast<int>(width));
    const int y1 = std::clamp(static_cast<int>(std::ceil((match.clip_v + match.clip_height - query.v_first) * to_y)), 0, static_cast<int>(height));
    const bool semi = match.key.semitransparent != 0;
    /* Equal whole scales put every sample on a texel centre, where filtering changes nothing. */
    const uint32_t scale_x = width / native_width, scale_y = height / native_height;
    const bool exact = width == scale_x * native_width && height == scale_y * native_height &&
        image.width == scale_x * match.source_width && image.height == scale_y * match.source_height;
    if (exact) {
        const int shift_x = (query.u_first - match.origin_u) * static_cast<int>(scale_x);
        const int shift_y = (query.v_first - match.origin_v) * static_cast<int>(scale_y);
        for (int y = y0; y < y1; ++y) {
            const uint8_t* source = image.rgba + static_cast<size_t>(y + shift_y) * image.stride + static_cast<size_t>(x0 + shift_x) * 4;
            uint8_t* output = rgba + (static_cast<size_t>(y) * width + x0) * 4;
            for (int x = x0; x < x1; ++x, source += 4, output += 4) {
                const uint8_t alpha = replacement_class(source, semi);
                if (alpha) std::memcpy(output, source, 4); else std::memset(output, 0, 4);
                output[3] = alpha;
            }
        }
        return;
    }
    for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
        const double u = query.u_first + (x + 0.5) / to_x;
        const double v = query.v_first + (y + 0.5) / to_y;
        if (u < match.clip_u || u >= match.clip_u + match.clip_width ||
            v < match.clip_v || v >= match.clip_v + match.clip_height) continue;
        replacement_pixel(image, semi, linear, (u - match.origin_u) * image.width / match.source_width,
            (v - match.origin_v) * image.height / match.source_height, rgba + (static_cast<size_t>(y) * width + x) * 4);
    }
}
std::shared_ptr<Composition> compose(const HdTextureDrawQuery& query,
    const std::array<DuckTextureMatch,kMaxParts>& matches, const DecodedParts& decoded, size_t count) {
    const unsigned per_word = 4u >> query.depth;
    const unsigned first_word = query.u_first / per_word, last_word = query.u_last / per_word;
    if (query.page_x + last_word >= 1024 || query.page_y + query.v_last >= 512) return {};
    const uint32_t native_width = query.u_last - query.u_first + 1;
    const uint32_t native_height = query.v_last - query.v_first + 1;
    std::array<uint16_t,256> palette{};
    const size_t palette_size = query.depth == HD_TEXTURE_DEPTH_4BPP ? 16 : query.depth == HD_TEXTURE_DEPTH_8BPP ? 256 : 0;
    for (size_t i = 0; i < palette_size; ++i)
        palette[i] = query.vram[(query.clut_y & 511u) * 1024u + ((query.clut_x + i) & 1023u)];
    std::vector<uint64_t> signature{
        static_cast<uint64_t>(query.page_x) | (static_cast<uint64_t>(query.page_y) << 16) | (static_cast<uint64_t>(query.depth) << 32),
        static_cast<uint64_t>(query.u_first) | (static_cast<uint64_t>(query.v_first) << 8) |
            (static_cast<uint64_t>(query.u_last) << 16) | (static_cast<uint64_t>(query.v_last) << 24),
        duck_texture_hash_rect(query.vram, query.vram_word_count, query.page_x + first_word,
            query.page_y + query.v_first, last_word - first_word + 1, native_height),
        duck_texture_hash_words_le(palette.data(), palette_size)};
    double scale_x = 1, scale_y = 1;
    const bool linear = duck_texture_pack_linear_filter(session->duck) != 0;
    signature.push_back(linear);
    for (size_t i = 0; i < count; ++i) {
        const auto& pixel = decoded.pixels[i];
        if (!pixel.rgba) continue;
        const auto& match = matches[i];
        scale_x = std::max(scale_x, static_cast<double>(pixel.width) / match.source_width);
        scale_y = std::max(scale_y, static_cast<double>(pixel.height) / match.source_height);
        signature.insert(signature.end(), {match.entry_id, static_cast<uint32_t>(match.origin_u),
            static_cast<uint32_t>(match.origin_v), match.source_width, match.source_height,
            static_cast<uint32_t>(match.clip_u), static_cast<uint32_t>(match.clip_v),
            match.clip_width, match.clip_height, pixel.width, pixel.height, match.key.semitransparent});
    }
    for (auto& cached : session->compositions)
        if (cached->signature == signature) { cached->last_use = ++session->composition_clock; return cached; }
    const double wanted_width = std::ceil(native_width * scale_x);
    const double wanted_height = std::ceil(native_height * scale_y);
    if (wanted_width > kCompositionDimension || wanted_height > kCompositionDimension) return {};
    const uint32_t width = static_cast<uint32_t>(wanted_width), height = static_cast<uint32_t>(wanted_height);
    const size_t bytes = static_cast<size_t>(width) * height * 4u;
    if (bytes > kCompositionBudget) return {};
    const auto start = std::chrono::steady_clock::now();
    if (start - session->compose_window > kComposeWindow) { session->compose_window = start; session->compose_work = {}; }
    if (session->compose_work > kComposeWork) return {};
    while (!session->compositions.empty() && (session->compositions.size() >= kCompositionCount ||
           session->composition_bytes + bytes > kCompositionBudget)) {
        auto oldest = std::min_element(session->compositions.begin(), session->compositions.end(),
            [](const auto& a, const auto& b) { return a->last_use < b->last_use; });
        session->composition_bytes -= (*oldest)->rgba.size(); session->compositions.erase(oldest);
    }
    auto result = std::make_shared<Composition>();
    result->signature = std::move(signature); result->width = width; result->height = height;
    result->source_width = native_width; result->source_height = native_height;
    result->origin_u = query.u_first; result->origin_v = query.v_first;
    result->rgba.resize(bytes);
    fill_native(query, palette, width, height, result->rgba.data());
    for (size_t i = 0; i < count; ++i)
        if (decoded.pixels[i].rgba)
            fill_replacement(query, matches[i], decoded.pixels[i], linear, width, height, result->rgba.data());
    result->cache_key = (UINT64_C(1) << 63) | ++composition_serial;
    result->last_use = ++session->composition_clock;
    session->compositions.push_back(result); session->composition_bytes += bytes;
    session->compose_work += std::chrono::steady_clock::now() - start;
    return result;
}
/* Whether a replacement part covers pixels of the draw. */
bool part_in_draw(const DuckTextureMatch& match, const HdTextureDrawQuery& query) {
    return match.clip_u <= query.u_last && match.clip_v <= query.v_last &&
           match.clip_u + match.clip_width > query.u_first && match.clip_v + match.clip_height > query.v_first;
}
/* The part of the page that gets one composed picture: around all replacements, or the whole page for a draw that
 * reaches outside them. Draws of one page then share it, however their own rectangles differ. */
HdTextureDrawQuery shared_region(const HdTextureDrawQuery& page, const HdTextureDrawQuery& draw,
                                 const std::array<DuckTextureMatch,kMaxParts>& matches, size_t count, bool& whole_page) {
    int u0 = 255, v0 = 255, u1 = 0, v1 = 0;
    for (size_t i = 0; i < count; ++i) {
        u0 = std::min<int>(u0, matches[i].clip_u); u1 = std::max<int>(u1, matches[i].clip_u + matches[i].clip_width - 1);
        v0 = std::min<int>(v0, matches[i].clip_v); v1 = std::max<int>(v1, matches[i].clip_v + matches[i].clip_height - 1);
    }
    whole_page = draw.u_first < u0 || draw.v_first < v0 || draw.u_last > u1 || draw.v_last > v1;
    HdTextureDrawQuery region = page;
    if (whole_page) return region;
    region.u_first = static_cast<uint8_t>(u0); region.u_last = static_cast<uint8_t>(u1);
    region.v_first = static_cast<uint8_t>(v0); region.v_last = static_cast<uint8_t>(v1);
    return region;
}
std::shared_ptr<Composition> page_composition(const HdTextureDrawQuery& page, const HdTextureDrawQuery& draw,
    const std::array<DuckTextureMatch,kMaxParts>& matches, size_t count) {
    const uint64_t stamp = duck_texture_pack_match_stamp(session->duck);
    bool whole_page = false;
    const HdTextureDrawQuery region = shared_region(page, draw, matches, count, whole_page);
    for (const auto& known : session->page_compositions)
        if (known.stamp == stamp && known.whole_page == whole_page) {
            known.composition->last_use = ++session->composition_clock; return known.composition;
        }
    DecodedParts decoded; size_t ready = 0;
    for (size_t i = 0; i < count; ++i) {
        const int state = duck_texture_pack_request_decode(session->duck, matches[i].entry_id);
        if (duck_texture_pack_acquire_decoded(session->duck, matches[i].entry_id, &decoded.pixels[i]) == HD_TEXTURE_LOOKUP_FOUND) ++ready;
        else if (state != HD_TEXTURE_LOOKUP_ERROR) return {};   /* still loading: one picture when all are there */
    }
    auto composition = ready ? compose(region, matches, decoded, count) : nullptr;
    if (composition) {
        if (session->page_compositions.size() >= kCompositionCount) session->page_compositions.pop_front();
        session->page_compositions.push_back({stamp, whole_page, composition});
    }
    return composition;
}
/* The replacement for a draw from a DuckStation pack: one picture that covers it, or the composed page. */
bool acquire_parts(const HdTextureDrawQuery& query, int semi, Lease& lease, GpuHdTextureImage& image) {
    HdTextureDrawQuery page = query;
    page.u_first = page.v_first = 0; page.u_last = page.v_last = 255;
    std::array<DuckTextureMatch,kMaxParts> matches{}; size_t count = 0;
    if (duck_texture_pack_match_parts(session->duck, &page, semi, matches.data(), matches.size(), &count) != HD_TEXTURE_LOOKUP_FOUND) return false;
    const DuckTextureMatch* only = nullptr; size_t used = 0;
    for (size_t i = 0; i < count; ++i) if (part_in_draw(matches[i], query)) { only = &matches[i]; ++used; }
    if (!used) return false;
    ++session->diag.matched_draws;
    if (used == 1 && only->clip_u <= query.u_first && only->clip_v <= query.v_first &&
        only->clip_u + only->clip_width > query.u_last && only->clip_v + only->clip_height > query.v_last) {
        duck_texture_pack_request_decode(session->duck, only->entry_id);
        if (duck_texture_pack_acquire_decoded(session->duck, only->entry_id, &lease.duck) != HD_TEXTURE_LOOKUP_FOUND) return false;
        image.rgba = lease.duck.rgba; image.width = lease.duck.width;
        image.height = lease.duck.height; image.stride = lease.duck.stride;
        image.source_width = only->source_width; image.source_height = only->source_height;
        image.origin_u = only->origin_u; image.origin_v = only->origin_v;
        image.cache_key = only->entry_id; image.alpha_mode = only->key.semitransparent ? 3 : 2;
        return true;
    }
    lease.composition = page_composition(page, query, matches, count);
    if (!lease.composition) return false;
    const auto& composed = *lease.composition;
    image.rgba = composed.rgba.data(); image.width = composed.width;
    image.height = composed.height; image.stride = composed.width * 4u;
    image.source_width = composed.source_width; image.source_height = composed.source_height;
    image.origin_u = composed.origin_u; image.origin_v = composed.origin_v;
    image.cache_key = composed.cache_key; image.alpha_mode = 4;
    return true;
}
/* ---- miss diagnostics (docs/HD_TEXTURES.md 5) ---------------------------
 * A packed page that does not match is invisible otherwise: the draw just falls
 * back to native art. Record the pages that *look* like they should have
 * matched (their palette or page CRC is in the pack, or the page CRC shares a
 * long prefix with a key) and print the hashes the pack would have needed. */
uint32_t rect_crc(const HdTextureDrawQuery& query, unsigned x0, unsigned y0,
                  unsigned width, unsigned height) {
    if (!query.vram || !width || !height) return 0;
    if (x0 + width > 1024u || y0 + height > 512u) return 0;   /* wrapped: diag only */
    std::vector<uint16_t> words;
    words.reserve(static_cast<size_t>(width) * height);
    for (unsigned row = 0; row < height; ++row) {
        const uint16_t* src = query.vram + static_cast<size_t>(y0 + row) * 1024u + x0;
        words.insert(words.end(), src, src + width);
    }
    return hd_texture_crc32_words_le(words.data(), words.size());
}

unsigned leading_equal_bits(uint32_t a, uint32_t b) {
    const uint32_t diff = a ^ b;
    if (!diff) return 32;
    unsigned bits = 0;
    for (uint32_t mask = 0x80000000u; mask && !(diff & mask); mask >>= 1) ++bits;
    return bits;
}

void record_miss(const HdTextureDrawQuery& query) {
    if (!session || session->keys.empty()) return;
    /* Hot path: every un-packed texture lands here. Once the probe table is
     * full nothing new can be learned, so stop scanning entirely. */
    if (session->probes.size() >= GPU_HD_PROBE_MAX) return;
    /* One probe per distinct page: the CRC pass is bounded, and a page that is
     * drawn thousands of times is only hashed once. */
    for (auto& probe : session->probes) {
        if (probe.page_x != query.page_x || probe.page_y != query.page_y ||
            probe.depth != query.depth)
            continue;
        ++probe.draws;
        for (auto& miss : session->misses) {
            if (miss.page_x == query.page_x && miss.page_y == query.page_y &&
                miss.depth == query.depth) {
                ++miss.draws;
                break;
            }
        }
        return;
    }

    const unsigned per_word = 4u >> query.depth;
    GpuHdTextureMissDiag miss{};
    miss.page_x = query.page_x; miss.page_y = query.page_y;
    miss.depth = query.depth;
    miss.clut_x = query.clut_x; miss.clut_y = query.clut_y;
    miss.u_first = query.u_first; miss.u_last = query.u_last;
    miss.v_first = query.v_first; miss.v_last = query.v_last;
    const unsigned page_words = query.depth == HD_TEXTURE_DEPTH_16BPP ? 256u
                              : query.depth == HD_TEXTURE_DEPTH_8BPP ? 128u : 64u;
    miss.page_hash = rect_crc(query, query.page_x, query.page_y, page_words, 256u);
    const unsigned first_word = query.u_first / per_word;
    const unsigned last_word = query.u_last / per_word;
    miss.footprint_hash = rect_crc(query, query.page_x + first_word,
                                   query.page_y + query.v_first,
                                   last_word - first_word + 1u,
                                   unsigned{query.v_last} - query.v_first + 1u);
    miss.palette_hash = hd_texture_hash_clut(query.vram, query.vram_word_count,
                                             query.clut_x, query.clut_y,
                                             query.depth);
    miss.nearest_prefix_bits = -1;
    for (const HdTexturePackKey& key : session->keys) {
        if (key.texture_hash == miss.page_hash) miss.page_key_known = 1;
        if (key.texture_hash == miss.footprint_hash) miss.footprint_key_known = 1;
        if (query.depth != HD_TEXTURE_DEPTH_16BPP && key.palette_hash == miss.palette_hash)
            miss.palette_key_known = 1;
        const unsigned bits = leading_equal_bits(miss.page_hash, key.texture_hash);
        if (miss.nearest_prefix_bits < 0 ||
            bits > static_cast<unsigned>(miss.nearest_prefix_bits)) {
            miss.nearest_prefix_bits = static_cast<int>(bits);
            miss.nearest_texture_hash = key.texture_hash;
            miss.nearest_palette_hash = key.palette_hash;
        }
    }
    miss.draws = 1;
    /* The rects the game actually uploaded for this page: the missing piece when
     * the CRC disagrees. Newest first, only those overlapping the page. */
    if (session->beetle) {
        HdTexturePackUpload uploads[16];
        const size_t total = hd_texture_pack_uploads(session->beetle, uploads, 16);
        const unsigned page_words = query.depth == HD_TEXTURE_DEPTH_16BPP ? 256u
                                  : query.depth == HD_TEXTURE_DEPTH_8BPP ? 128u : 64u;
        for (size_t i = 0; i < total && miss.upload_count < 4; ++i) {
            const int ux = uploads[i].x, uy = uploads[i].y;
            const int uw = uploads[i].width_words, uh = uploads[i].height;
            if (ux + uw <= (int)query.page_x || ux >= (int)query.page_x + (int)page_words ||
                uy + uh <= (int)query.page_y || uy >= (int)query.page_y + 256)
                continue;
            miss.uploads[miss.upload_count].x = uploads[i].x;
            miss.uploads[miss.upload_count].y = uploads[i].y;
            miss.uploads[miss.upload_count].width_words = uploads[i].width_words;
            miss.uploads[miss.upload_count].height = uploads[i].height;
            miss.uploads[miss.upload_count].hash = uploads[i].hash;
            ++miss.upload_count;
        }
    }
    session->probes.push_back({miss.page_x, miss.page_y, miss.depth, 1});
    /* Always keep the first two pages (so `diag` is never empty on a run that
     * drew textured prims), then only pages the pack was plausibly authored for:
     * palette/CRC in the pack, or a 16+ bit CRC prefix match. */
    const bool first_pages = session->misses.size() < 2;
    const bool interesting = miss.page_key_known || miss.footprint_key_known ||
                             miss.palette_key_known || miss.nearest_prefix_bits >= 16;
    if ((!interesting && !first_pages) || session->misses.size() >= GPU_HD_MISS_DIAG_MAX) return;
    session->misses.push_back(miss);
    std::fprintf(stderr,
        "psxrecomp: hd pack miss page=%u,%u depth=%u clut=%u,%u "
        "page_crc=%08X footprint_crc=%08X palette_crc=%08X "
        "nearest=%08X-%08X (%d bits) page_key=%d footprint_key=%d palette_key=%d"
        " uploads=%d",
        miss.page_x, miss.page_y, miss.depth, miss.clut_x, miss.clut_y,
        miss.page_hash, miss.footprint_hash, miss.palette_hash,
        miss.nearest_texture_hash, miss.nearest_palette_hash,
        miss.nearest_prefix_bits, miss.page_key_known, miss.footprint_key_known,
        miss.palette_key_known, miss.upload_count);
    for (int i = 0; i < miss.upload_count; ++i)
        std::fprintf(stderr, " [%ux%u@%u,%u %08X]",
                     miss.uploads[i].width_words, miss.uploads[i].height,
                     miss.uploads[i].x, miss.uploads[i].y, miss.uploads[i].hash);
    std::fprintf(stderr, "\n");
}

void dump_query(const HdTextureDrawQuery& query, int semi) {
    if (!session->dump || session->dump_failed) return;
    char error[256]{};
    const int status = duck_texture_pack_dump_draw(session->duck, &query, semi, error, sizeof(error));
    if (status == HD_TEXTURE_LOOKUP_FOUND) ++session->diag.dumped_textures;
    if (status < 0) {
        /* Keep the configured raster authority until a safe session boundary.
         * Tearing it down inside a pre-draw query would lose command order. */
        session->dump_failed = true;
        session->dump_error = error;
    }
}
}

extern "C" int gpu_hd_textures_configure(const char* root, int replacements,
                                          int dump, char* error, size_t capacity) {
    if (error && capacity) error[0] = 0;
    if ((!root || !root[0]) && !replacements && !dump) {
        gpu_hd_textures_shutdown(); return 1;
    }
    if (!root || !root[0]) { fail(error, capacity, "Select an external texture-pack directory."); return 0; }
    try {
        auto next = std::make_unique<Session>();
        next->root = root; next->replacements = replacements != 0; next->dump = dump != 0;
        const bool beetle = is_beetle_root(std::filesystem::u8path(root));
        if (beetle) {
            if (!hd_texture_pack_create(root, &next->beetle, error, capacity)) return 0;
        } else {
            char ignored[256]{};
            hd_texture_pack_create(root, &next->beetle, ignored, sizeof(ignored));
        }
        if (!next->beetle) {
            auto directory = std::filesystem::u8path(root);
            if (directory.filename().u8string() == "replacements") directory = directory.parent_path();
            std::filesystem::create_directories(directory / "replacements");
            std::filesystem::create_directories(directory / "dumps");
        }
        if (!duck_texture_pack_create(root, &next->duck, error, capacity)) return 0;
        next->misses.clear();
        next->probes.clear();
        if (next->beetle) {
            const size_t key_count = hd_texture_pack_keys(next->beetle, nullptr, 0);
            next->keys.resize(key_count);
            if (key_count)
                hd_texture_pack_keys(next->beetle, next->keys.data(), key_count);
        }
        if (session) {
            char dump_error[256]{};
            if (duck_texture_pack_flush_dumps(session->duck, dump_error, sizeof(dump_error)) < 0) {
                session->dump_error = dump_error;
                fail(error, capacity, dump_error); return 0;
            }
        }
        if (session && (session->replacements || session->dump) && session->root == next->root) {
            if (!duck_texture_pack_copy_tracking(next->duck, session->duck)) {
                fail(error, capacity, "Could not preserve texture-upload tracking during reload."); return 0;
            }
            if (session->beetle && next->beetle) {
                uint8_t* saved = nullptr; size_t saved_size = 0;
                if (!hd_texture_pack_tracking_state_save(session->beetle, &saved, &saved_size)) {
                    fail(error, capacity, "Could not save Beetle texture-upload tracking during reload."); return 0;
                }
                const int restored = hd_texture_pack_tracking_state_load(next->beetle, saved, saved_size);
                std::free(saved);
                if (!restored) { fail(error, capacity, "Could not restore Beetle texture-upload tracking during reload."); return 0; }
            }
        }
        /* This also flushes all queued users before old replacement textures
         * and pixel leases may be destroyed. */
        gl_renderer_set_hd_texture_mode(next->replacements || next->dump);
        gl_renderer_clear_hd_texture_cache();
        session = std::move(next); ++generation;
        /* The renderer asks the session whether it dumps, which decides the mode; the new one is known only now. */
        if (session->dump) gl_renderer_set_hd_texture_mode(1);
        DuckTexturePackInfo info{};
        duck_texture_pack_get_info(session->duck, &info);
        size_t replacements_found = info.replacement_count;
        size_t ambiguous = info.ambiguous_count;
        if (session->beetle) {
            HdTexturePackInfo beetle_info{};
            hd_texture_pack_get_info(session->beetle, &beetle_info);
            replacements_found = beetle_info.unique_key_count;
            ambiguous = beetle_info.ambiguous_key_count;
        }
        std::fprintf(stdout, "psxrecomp: texture pack '%s': %zu replacements, %zu ambiguous, %zu ignored\n",
                     session->root.c_str(), replacements_found, ambiguous, info.ignored_count);
        if (info.diagnostic && info.diagnostic[0])
            std::fprintf(stderr, "psxrecomp: texture pack: %s\n", info.diagnostic);
        return 1;
    } catch (const std::exception& exception) {
        fail(error, capacity, exception.what()); return 0;
    }
}
extern "C" void gpu_hd_textures_shutdown(void) {
    gl_renderer_set_hd_texture_mode(0);
    gl_renderer_clear_hd_texture_cache();
    session.reset(); ++generation;
}
extern "C" int gpu_hd_textures_reload(char* error, size_t capacity) {
    if (!session) { fail(error, capacity, "No texture-pack session is active."); return 0; }
    const std::string root = session->root;
    return gpu_hd_textures_configure(root.c_str(), session->replacements, session->dump, error, capacity);
}
extern "C" void gpu_hd_textures_set_dump_enabled(int enabled) {
    if (!session || session->dump == (enabled != 0)) return;
    if (enabled && !session->replacements) gpu_hd_textures_reset_tracking();
    if (!enabled) {
        char error[256]{};
        if (duck_texture_pack_flush_dumps(session->duck, error, sizeof(error)) < 0) {
            session->dump_error = error; session->dump_failed = true; return;
        }
    }
    gl_renderer_set_hd_texture_mode(session->replacements || enabled);
    session->dump = enabled != 0;
    session->dump_failed = false;
}
namespace { struct Parked { std::string root; bool replacements = false, dump = false; } parked; }
extern "C" void gpu_hd_textures_set_paused(int paused) {
    if (paused) {
        if (!session || !gpu_hd_textures_active()) return;
        parked.root = session->root; parked.replacements = session->replacements; parked.dump = session->dump;
        gpu_hd_textures_shutdown();
    } else if (!parked.root.empty()) {
        char error[256]{};
        if (!gpu_hd_textures_configure(parked.root.c_str(), parked.replacements, parked.dump, error, sizeof(error)))
            std::fprintf(stderr, "psxrecomp: HD textures resume: %s\n", error);
        parked.root.clear();
    }
}
extern "C" int gpu_hd_textures_replacements_enabled(void) { return session && session->replacements; }
extern "C" int gpu_hd_textures_dump_enabled(void) { return session && session->dump; }
extern "C" int gpu_hd_textures_active(void) { return session && (session->replacements || session->dump); }
extern "C" void gpu_hd_textures_get_diag(GpuHdTextureDiag* out) {
    if (!out) return;
    *out = {};
    if (!session) { out->root = ""; out->diagnostic = ""; return; }
    *out = session->diag;
    out->root = session->root.c_str(); out->active = gpu_hd_textures_active();
    out->replacements = session->replacements; out->dump = session->dump && !session->dump_failed;
    out->format = session->beetle ? 1 : 2;
    DuckTexturePackInfo info{}; duck_texture_pack_get_info(session->duck, &info);
    out->dumped_textures = info.queued_dump_count; out->pending_dump_sources = info.pending_dump_sources;
    if (session->beetle) { HdTexturePackInfo beetle_info{}; hd_texture_pack_get_info(session->beetle, &beetle_info); out->replacement_count = beetle_info.unique_key_count; }
    else out->replacement_count = info.replacement_count;
    std::string diagnostic = info.diagnostic ? info.diagnostic : "";
    if (!session->dump_error.empty()) {
        if (!diagnostic.empty()) diagnostic += "; ";
        diagnostic += session->dump_error;
    }
    if (session->diagnostics.empty() || session->diagnostics.back() != diagnostic)
        session->diagnostics.push_back(std::move(diagnostic));
    out->diagnostic = session->diagnostics.back().c_str();
}
extern "C" void gpu_hd_textures_note_applied(void) { if (session) ++session->diag.applied_draws; }
extern "C" void gpu_hd_textures_note_texture(uint32_t width, uint32_t height) {
    if (!session) return;
    ++session->diag.materialized_textures;
    session->diag.pixels_replaced += static_cast<uint64_t>(width) * height;
}
extern "C" int gpu_hd_textures_miss_diag(GpuHdTextureMissDiag* out, int capacity) {
    if (!session || !out || capacity <= 0) return 0;
    const int total = static_cast<int>(session->misses.size());
    const int copy = total < capacity ? total : capacity;
    for (int i = 0; i < copy; ++i) out[i] = session->misses[static_cast<size_t>(i)];
    return total;
}
extern "C" void gpu_hd_textures_set_vram(const uint16_t* vram) { native_vram = vram; gpu_hd_textures_reset_tracking(); }
extern "C" void gpu_hd_textures_reset_tracking(void) {
    if (!session) return;
    gl_renderer_clear_hd_texture_cache();
    session->compositions.clear(); session->composition_bytes = 0; session->page_compositions.clear();
    session->copy_pending = false;
    hd_texture_pack_reset_tracking(session->beetle);
    duck_texture_pack_reset_tracking(session->duck);
}
extern "C" void gpu_hd_textures_begin_upload(int x, int y, int width, int height) {
    /* The GP0 header arrives before native payload writes. Complete uploads
     * establish their fresh provenance only in track_upload(), after writing. */
    gpu_hd_textures_invalidate(x, y, width, height);
}
extern "C" void gpu_hd_textures_begin_copy(int sx, int sy, int dx, int dy, int width, int height) {
    if (!session || !native_vram) return;
    session->copy_pending = false;
    if (width < 1 || width > 1024 || height < 1 || height > 512) { gpu_hd_textures_reset_tracking(); return; }
    hd_texture_pack_invalidate(session->beetle, dx & 1023, dy & 511, width, height);
    session->copy_pending = duck_texture_pack_begin_copy(session->duck, sx & 1023, sy & 511,
        dx & 1023, dy & 511, width, height, native_vram, kVramWords) > 0;
    if (!session->copy_pending)
        duck_texture_pack_invalidate(session->duck, dx & 1023, dy & 511, width, height);
}
extern "C" void gpu_hd_textures_end_copy(void) {
    if (!session || !session->copy_pending) return;
    session->copy_pending = false;
    if (duck_texture_pack_end_copy(session->duck, native_vram, kVramWords) < 0)
        gpu_hd_textures_reset_tracking();
}
extern "C" void gpu_hd_textures_invalidate(int x, int y, int width, int height) {
    if (!session || width < 1 || height < 1) return;
    if (width > 1024 || height > 512) { gpu_hd_textures_reset_tracking(); return; }
    hd_texture_pack_invalidate(session->beetle, x & 1023, y & 511, width, height);
    duck_texture_pack_invalidate(session->duck, x & 1023, y & 511, width, height);
}
extern "C" void gpu_hd_textures_track_upload(int x, int y, int width, int height,
                                             const uint16_t* words) {
    if (!session || !native_vram || !words || width < 1 || width > 1024 || height < 1 || height > 512) return;
    if (width == 1024 && height == 512) { gpu_hd_textures_reset_tracking(); return; }
    /* gpu.c's A0 staging already contains post-mask words. Read the canonical
     * mirror here also for host-initiated transfers which use raw input. */
    const size_t count = static_cast<size_t>(width) * height;
    std::unique_ptr<uint16_t[]> applied(new (std::nothrow) uint16_t[count]);
    if (!applied) { gpu_hd_textures_reset_tracking(); return; }
    for (int row = 0; row < height; ++row)
        for (int col = 0; col < width; ++col)
            applied[static_cast<size_t>(row) * width + col] =
                native_vram[((y + row) & 511) * 1024 + ((x + col) & 1023)];
    /* PSXRECOMP_HD_TRACE_UPLOADS=1: one stderr line per tracked upload with the
     * CRC-32 pack key it creates. Authoring aid: the key a replacement PNG must
     * carry is not derivable from the disc file when the page is post-processed,
     * and `hd_pack` only reports uploads for pages its miss diagnostic keeps. */
    static int trace_uploads = -1;
    if (trace_uploads < 0) {
        const char* value = std::getenv("PSXRECOMP_HD_TRACE_UPLOADS");
        trace_uploads = value && value[0] && value[0] != '0';
    }
    uint32_t texture_hash = 0;
    hd_texture_pack_track_upload(session->beetle, x & 1023, y & 511, width, height,
                                 applied.get(), count, &texture_hash);
    if (trace_uploads) {
        std::fprintf(stderr, "psxrecomp: hd upload %dx%d@%d,%d hash=%08x\n",
                     width, height, x & 1023, y & 511, texture_hash);
    }
    duck_texture_pack_track_upload(session->duck, x & 1023, y & 511, width, height,
                                   native_vram, kVramWords);
}
extern "C" int gpu_hd_textures_acquire_draw(uint16_t tp, uint16_t cx, uint16_t cy,
                                            const int limits[4], uint32_t window,
                                            int semi, GpuHdTextureImage* image) {
    if (!image) return 0;
    *image = {};
    if (!session) return 0;
    ++session->diag.draw_queries;
    HdTextureDrawQuery query{};
    if (!make_query(tp, cx, cy, limits, window, query)) return 0;
    dump_query(query, semi);
    if (!session->replacements) return 0;
    auto lease = std::unique_ptr<Lease>(new (std::nothrow) Lease);
    if (!lease) return 0;
    if (session->beetle) {
        HdTextureMatch match{};
        if (hd_texture_pack_match(session->beetle, &query, &match) != HD_TEXTURE_LOOKUP_FOUND) {
            record_miss(query);
            return 0;
        }
        ++session->diag.matched_draws;
        /* PSXRECOMP_HD_TRACE_MATCH=1: name the keys that actually matched, once
         * per distinct key. Authoring aid: "overrides > 0" alone does not say
         * which texture was replaced. */
        static int trace_match = -1;
        if (trace_match < 0) {
            const char* value = std::getenv("PSXRECOMP_HD_TRACE_MATCH");
            trace_match = value && value[0] && value[0] != '0';
        }
        if (trace_match) {
            static uint32_t seen[32];
            static int seen_count = 0;
            bool known = false;
            for (int i = 0; i < seen_count; ++i)
                if (seen[i] == match.entry.texture_hash) known = true;
            if (!known && seen_count < 32) {
                seen[seen_count++] = match.entry.texture_hash;
                std::fprintf(stderr,
                             "psxrecomp: hd match %08x-%08x page=%d,%d depth=%u uv=%d,%d..%d,%d upload=%ux%u\n",
                             match.entry.texture_hash, match.entry.palette_hash,
                             query.page_x, query.page_y, query.depth,
                             query.u_first, query.v_first, query.u_last, query.v_last,
                             match.upload_width_words, match.upload_height);
            }
        }
        hd_texture_pack_request_decode(session->beetle, match.entry.texture_hash, match.entry.palette_hash);
        if (hd_texture_pack_acquire_decoded(session->beetle, match.entry.texture_hash,
                                          match.entry.palette_hash, &lease->beetle) != HD_TEXTURE_LOOKUP_FOUND) return 0;
        const unsigned pixels_per_word = 4u >> query.depth;
        image->rgba = lease->beetle.rgba; image->width = lease->beetle.width;
        image->height = lease->beetle.height; image->stride = lease->beetle.stride;
        image->source_width = match.upload_width_words * pixels_per_word;
        image->source_height = match.upload_height;
        image->origin_u = query.u_first - (match.source_word_x * pixels_per_word + (query.u_first % pixels_per_word));
        image->origin_v = query.v_first - match.source_y;
        image->cache_key = (static_cast<uint64_t>(match.entry.texture_hash) << 32) | match.entry.palette_hash;
        image->alpha_mode = 1;
    } else {
        try { if (!acquire_parts(query, semi, *lease, *image)) return 0; }
        catch (const std::exception&) { return 0; }
    }
    image->generation = generation; image->lease = lease.release();
    ++session->diag.ready_draws;
    return 1;
}
extern "C" void gpu_hd_textures_release_image(GpuHdTextureImage* image) {
    if (!image) return;
    delete static_cast<Lease*>(image->lease); *image = {};
}
extern "C" void gpu_hd_textures_observe_draw(uint16_t tp, uint16_t cx, uint16_t cy,
    const int limits[4], uint32_t window, int semi) {
    if (!session || !session->dump || session->dump_failed) return;
    HdTextureDrawQuery query{};
    if (make_query(tp, cx, cy, limits, window, query)) {
        ++session->diag.draw_queries; dump_query(query, semi);
    }
}
