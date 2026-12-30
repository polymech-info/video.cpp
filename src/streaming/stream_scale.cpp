#include "pm/video/stream_scale.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <vector>

namespace pm::video {
namespace {

bool packed_rgb_bytes(int width, int height, std::size_t& out) noexcept
{
    if (width <= 0 || height <= 0)
        return false;
    if (width > std::numeric_limits<int>::max() / 3)
        return false;
    const auto row = static_cast<std::size_t>(width) * 3u;
    const auto rows = static_cast<std::size_t>(height);
    if (rows > std::numeric_limits<std::size_t>::max() / row)
        return false;
    out = row * rows;
    return true;
}

void downsample_2x2(const std::uint8_t* src,
                    int src_stride,
                    int dst_w,
                    int dst_h,
                    std::uint8_t* dst) noexcept
{
    const std::size_t sstride = static_cast<std::size_t>(src_stride);
    const std::size_t dstride = static_cast<std::size_t>(dst_w) * 3u;
    for (int dy = 0; dy < dst_h; ++dy) {
        const std::uint8_t* r0 = src + static_cast<std::size_t>(dy * 2) * sstride;
        const std::uint8_t* r1 = r0 + sstride;
        std::uint8_t* drow = dst + static_cast<std::size_t>(dy) * dstride;
        for (int dx = 0; dx < dst_w; ++dx) {
            const std::size_t sx = static_cast<std::size_t>(dx * 2) * 3u;
            const std::size_t doff = static_cast<std::size_t>(dx) * 3u;
            for (int c = 0; c < 3; ++c) {
                const unsigned sum =
                    static_cast<unsigned>(r0[sx + c]) +
                    static_cast<unsigned>(r0[sx + 3 + c]) +
                    static_cast<unsigned>(r1[sx + c]) +
                    static_cast<unsigned>(r1[sx + 3 + c]);
                drow[doff + c] = static_cast<std::uint8_t>((sum + 2u) >> 2);
            }
        }
    }
}

void downsample_4x4(const std::uint8_t* src,
                    int src_stride,
                    int dst_w,
                    int dst_h,
                    std::uint8_t* dst) noexcept
{
    const std::size_t sstride = static_cast<std::size_t>(src_stride);
    const std::size_t dstride = static_cast<std::size_t>(dst_w) * 3u;
    for (int dy = 0; dy < dst_h; ++dy) {
        const std::uint8_t* r0 = src + static_cast<std::size_t>(dy * 4) * sstride;
        const std::uint8_t* r1 = r0 + sstride;
        const std::uint8_t* r2 = r1 + sstride;
        const std::uint8_t* r3 = r2 + sstride;
        std::uint8_t* drow = dst + static_cast<std::size_t>(dy) * dstride;
        for (int dx = 0; dx < dst_w; ++dx) {
            const std::size_t sx = static_cast<std::size_t>(dx * 4) * 3u;
            const std::size_t doff = static_cast<std::size_t>(dx) * 3u;
            for (int c = 0; c < 3; ++c) {
                const unsigned sum =
                    static_cast<unsigned>(r0[sx + c]) + static_cast<unsigned>(r0[sx + 3 + c]) +
                    static_cast<unsigned>(r0[sx + 6 + c]) + static_cast<unsigned>(r0[sx + 9 + c]) +
                    static_cast<unsigned>(r1[sx + c]) + static_cast<unsigned>(r1[sx + 3 + c]) +
                    static_cast<unsigned>(r1[sx + 6 + c]) + static_cast<unsigned>(r1[sx + 9 + c]) +
                    static_cast<unsigned>(r2[sx + c]) + static_cast<unsigned>(r2[sx + 3 + c]) +
                    static_cast<unsigned>(r2[sx + 6 + c]) + static_cast<unsigned>(r2[sx + 9 + c]) +
                    static_cast<unsigned>(r3[sx + c]) + static_cast<unsigned>(r3[sx + 3 + c]) +
                    static_cast<unsigned>(r3[sx + 6 + c]) + static_cast<unsigned>(r3[sx + 9 + c]);
                drow[doff + c] = static_cast<std::uint8_t>((sum + 8u) >> 4);
            }
        }
    }
}

void horizontal_2_to_1(const std::uint8_t* srow, int dst_w, std::uint8_t* hrow) noexcept
{
    for (int dx = 0; dx < dst_w; ++dx) {
        const std::uint8_t* p = srow + static_cast<std::size_t>(dx) * 6u;
        std::uint8_t* q = hrow + static_cast<std::size_t>(dx) * 3u;
        q[0] = static_cast<std::uint8_t>((static_cast<unsigned>(p[0]) + static_cast<unsigned>(p[3]) + 1u) >> 1);
        q[1] = static_cast<std::uint8_t>((static_cast<unsigned>(p[1]) + static_cast<unsigned>(p[4]) + 1u) >> 1);
        q[2] = static_cast<std::uint8_t>((static_cast<unsigned>(p[2]) + static_cast<unsigned>(p[5]) + 1u) >> 1);
    }
}

void horizontal_4_to_1(const std::uint8_t* srow, int dst_w, std::uint8_t* hrow) noexcept
{
    for (int dx = 0; dx < dst_w; ++dx) {
        const std::uint8_t* p = srow + static_cast<std::size_t>(dx) * 12u;
        std::uint8_t* q = hrow + static_cast<std::size_t>(dx) * 3u;
        for (int c = 0; c < 3; ++c) {
            const unsigned sum =
                static_cast<unsigned>(p[c]) + static_cast<unsigned>(p[3 + c]) +
                static_cast<unsigned>(p[6 + c]) + static_cast<unsigned>(p[9 + c]);
            q[c] = static_cast<std::uint8_t>((sum + 2u) >> 2);
        }
    }
}

void horizontal_4_to_3(const std::uint8_t* srow, int dst_w, std::uint8_t* hrow) noexcept
{
    const int blocks = dst_w / 3;
    for (int b = 0; b < blocks; ++b) {
        const std::uint8_t* p = srow + static_cast<std::size_t>(b) * 12u;
        std::uint8_t* q = hrow + static_cast<std::size_t>(b) * 9u;
        for (int c = 0; c < 3; ++c) {
            const unsigned s0 = p[c];
            const unsigned s1 = p[3 + c];
            const unsigned s2 = p[6 + c];
            const unsigned s3 = p[9 + c];
            q[c]     = static_cast<std::uint8_t>((3u * s0 + s1 + 2u) >> 2);
            q[3 + c] = static_cast<std::uint8_t>((s1 + s2 + 1u) >> 1);
            q[6 + c] = static_cast<std::uint8_t>((s2 + 3u * s3 + 2u) >> 2);
        }
    }
}

void horizontal_8_to_3(const std::uint8_t* srow, int dst_w, std::uint8_t* hrow) noexcept
{
    const int blocks = dst_w / 3;
    for (int b = 0; b < blocks; ++b) {
        const std::uint8_t* p = srow + static_cast<std::size_t>(b) * 24u;
        std::uint8_t* q = hrow + static_cast<std::size_t>(b) * 9u;
        for (int c = 0; c < 3; ++c) {
            const unsigned s0 = p[c];
            const unsigned s1 = p[3 + c];
            const unsigned s2 = p[6 + c];
            const unsigned s3 = p[9 + c];
            const unsigned s4 = p[12 + c];
            const unsigned s5 = p[15 + c];
            const unsigned s6 = p[18 + c];
            const unsigned s7 = p[21 + c];
            q[c]     = static_cast<std::uint8_t>((3u * s0 + 3u * s1 + 2u * s2 + 4u) >> 3);
            q[3 + c] = static_cast<std::uint8_t>((s2 + 3u * s3 + 3u * s4 + s5 + 4u) >> 3);
            q[6 + c] = static_cast<std::uint8_t>((2u * s5 + 3u * s6 + 3u * s7 + 4u) >> 3);
        }
    }
}

bool downsample_4_to_3_both(const std::uint8_t* src,
                            int src_stride,
                            int dst_w,
                            int dst_h,
                            std::uint8_t* dst)
{
    const int dst_row = dst_w * 3;
    std::vector<std::uint8_t> h0, h1, h2, h3;
    try {
        h0.resize(static_cast<std::size_t>(dst_row));
        h1.resize(static_cast<std::size_t>(dst_row));
        h2.resize(static_cast<std::size_t>(dst_row));
        h3.resize(static_cast<std::size_t>(dst_row));
    } catch (const std::bad_alloc&) {
        return false;
    }

    const std::size_t sstride = static_cast<std::size_t>(src_stride);
    const std::size_t dstride = static_cast<std::size_t>(dst_row);
    const int vblocks = dst_h / 3;
    for (int vb = 0; vb < vblocks; ++vb) {
        const std::uint8_t* sr = src + static_cast<std::size_t>(vb * 4) * sstride;
        horizontal_4_to_3(sr + 0 * sstride, dst_w, h0.data());
        horizontal_4_to_3(sr + 1 * sstride, dst_w, h1.data());
        horizontal_4_to_3(sr + 2 * sstride, dst_w, h2.data());
        horizontal_4_to_3(sr + 3 * sstride, dst_w, h3.data());

        std::uint8_t* d0 = dst + static_cast<std::size_t>(vb * 3 + 0) * dstride;
        std::uint8_t* d1 = d0 + dstride;
        std::uint8_t* d2 = d1 + dstride;
        for (int i = 0; i < dst_row; ++i) {
            const unsigned r0 = h0[static_cast<std::size_t>(i)];
            const unsigned r1 = h1[static_cast<std::size_t>(i)];
            const unsigned r2 = h2[static_cast<std::size_t>(i)];
            const unsigned r3 = h3[static_cast<std::size_t>(i)];
            d0[i] = static_cast<std::uint8_t>((3u * r0 + r1 + 2u) >> 2);
            d1[i] = static_cast<std::uint8_t>((r1 + r2 + 1u) >> 1);
            d2[i] = static_cast<std::uint8_t>((r2 + 3u * r3 + 2u) >> 2);
        }
    }
    return true;
}

struct AxisTap {
    int           src_index = 0;
    std::uint32_t weight    = 0;
};

struct AxisSpan {
    std::uint32_t tap_offset = 0;
    std::uint32_t tap_count  = 0;
};

constexpr std::uint32_t kFixedShift = 16u;
constexpr std::uint32_t kFixedScale = 1u << kFixedShift;
constexpr std::uint32_t kFixedHalf  = 1u << (kFixedShift - 1u);

struct AxisPlan {
    std::vector<AxisSpan> spans;
    std::vector<AxisTap>  taps;
};

bool build_axis_plan(int src_len, int dst_len, AxisPlan& out)
{
    try {
        out.spans.resize(static_cast<std::size_t>(dst_len));
        out.taps.clear();
        out.taps.reserve(static_cast<std::size_t>(src_len) + static_cast<std::size_t>(dst_len));
    } catch (const std::bad_alloc&) {
        return false;
    }

    const std::uint64_t sl = static_cast<std::uint64_t>(src_len);
    const std::uint64_t dl = static_cast<std::uint64_t>(dst_len);

    int s = 0;
    std::uint64_t s_lo = 0;
    std::uint64_t s_hi = dl;
    for (int d = 0; d < dst_len; ++d) {
        const std::uint64_t d_lo = static_cast<std::uint64_t>(d) * sl;
        const std::uint64_t d_hi = d_lo + sl;
        while (s < src_len && s_hi <= d_lo) {
            ++s;
            s_lo = s_hi;
            s_hi += dl;
        }
        const std::uint32_t offset = static_cast<std::uint32_t>(out.taps.size());
        int cur = s;
        std::uint64_t cur_lo = s_lo;
        std::uint64_t cur_hi = s_hi;
        std::uint32_t sum_q = 0;
        std::uint32_t best_idx = offset;
        std::uint64_t best_rem = 0;
        while (cur < src_len && cur_lo < d_hi) {
            const std::uint64_t ov_lo = std::max(cur_lo, d_lo);
            const std::uint64_t ov_hi = std::min(cur_hi, d_hi);
            const std::uint64_t num = (ov_hi - ov_lo) * static_cast<std::uint64_t>(kFixedScale);
            const std::uint32_t q = static_cast<std::uint32_t>(num / sl);
            const std::uint64_t rem = num % sl;
            const std::uint32_t idx = static_cast<std::uint32_t>(out.taps.size());
            if (idx == offset || rem > best_rem) {
                best_idx = idx;
                best_rem = rem;
            }
            out.taps.push_back({cur, q});
            sum_q += q;
            if (cur_hi <= d_hi) {
                ++cur;
                cur_lo = cur_hi;
                cur_hi += dl;
            } else {
                break;
            }
        }
        const std::uint32_t count = static_cast<std::uint32_t>(out.taps.size()) - offset;
        if (count > 0 && sum_q < kFixedScale) {
            out.taps[best_idx].weight += (kFixedScale - sum_q);
        } else if (count > 0 && sum_q > kFixedScale) {
            const std::uint32_t excess = sum_q - kFixedScale;
            if (out.taps[best_idx].weight >= excess)
                out.taps[best_idx].weight -= excess;
        }
        s = cur;
        s_lo = cur_lo;
        s_hi = cur_hi;
        out.spans[static_cast<std::size_t>(d)] = {offset, count};
    }
    return true;
}

void apply_horizontal_plan(const std::uint8_t* srow,
                           int src_w,
                           int dst_w,
                           const AxisPlan& plan,
                           std::uint8_t* hrow) noexcept
{
    if (src_w == dst_w) {
        std::memcpy(hrow, srow, static_cast<std::size_t>(dst_w) * 3u);
        return;
    }
    if (src_w == dst_w * 2) {
        horizontal_2_to_1(srow, dst_w, hrow);
        return;
    }
    if (src_w == dst_w * 4) {
        horizontal_4_to_1(srow, dst_w, hrow);
        return;
    }
    if (src_w * 3 == dst_w * 4 && (dst_w % 3) == 0) {
        horizontal_4_to_3(srow, dst_w, hrow);
        return;
    }
    if (src_w * 3 == dst_w * 8 && (dst_w % 3) == 0) {
        horizontal_8_to_3(srow, dst_w, hrow);
        return;
    }
    const AxisTap* taps = plan.taps.data();
    const AxisSpan* spans = plan.spans.data();
    for (int dx = 0; dx < dst_w; ++dx) {
        const AxisSpan sp = spans[dx];
        std::uint32_t a0 = kFixedHalf, a1 = kFixedHalf, a2 = kFixedHalf;
        const AxisTap* t = taps + sp.tap_offset;
        for (std::uint32_t k = 0; k < sp.tap_count; ++k) {
            const std::uint8_t* p = srow + static_cast<std::size_t>(t[k].src_index) * 3u;
            const std::uint32_t w = t[k].weight;
            a0 += static_cast<std::uint32_t>(p[0]) * w;
            a1 += static_cast<std::uint32_t>(p[1]) * w;
            a2 += static_cast<std::uint32_t>(p[2]) * w;
        }
        std::uint8_t* out = hrow + static_cast<std::size_t>(dx) * 3u;
        out[0] = static_cast<std::uint8_t>(a0 >> kFixedShift);
        out[1] = static_cast<std::uint8_t>(a1 >> kFixedShift);
        out[2] = static_cast<std::uint8_t>(a2 >> kFixedShift);
    }
}

} // namespace

bool downsample_bgr24_area(const VideoFrame& src,
                           int dst_w,
                           int dst_h,
                           std::vector<std::uint8_t>& dst_bytes)
{
    auto reject = [&] {
        dst_bytes.clear();
        return false;
    };

    if (!rgb_frame_fits(src))
        return reject();
    if (dst_w <= 0 || dst_h <= 0 || dst_w > src.width || dst_h > src.height)
        return reject();

    std::size_t need = 0;
    if (!packed_rgb_bytes(dst_w, dst_h, need))
        return reject();

    if (dst_bytes.size() != need) {
        try {
            dst_bytes.assign(need, 0);
        } catch (const std::bad_alloc&) {
            dst_bytes.clear();
            return false;
        }
    }

    const int src_row = src.width * 3;
    const int src_stride = src.stride > 0 ? src.stride : src_row;
    const int dst_row = dst_w * 3;

    if (src.width == dst_w && src.height == dst_h) {
        if (src_stride == dst_row) {
            std::memcpy(dst_bytes.data(), src.data.data(), need);
        } else {
            for (int y = 0; y < dst_h; ++y) {
                std::memcpy(
                    dst_bytes.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst_row),
                    src.data.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(src_stride),
                    static_cast<std::size_t>(dst_row));
            }
        }
        return true;
    }

    if (src.width == dst_w * 2 && src.height == dst_h * 2) {
        downsample_2x2(src.data.data(), src_stride, dst_w, dst_h, dst_bytes.data());
        return true;
    }

    if (src.width == dst_w * 4 && src.height == dst_h * 4) {
        downsample_4x4(src.data.data(), src_stride, dst_w, dst_h, dst_bytes.data());
        return true;
    }

    if (src.width * 3 == dst_w * 4 && src.height * 3 == dst_h * 4
        && (dst_w % 3) == 0 && (dst_h % 3) == 0) {
        if (!downsample_4_to_3_both(src.data.data(), src_stride, dst_w, dst_h, dst_bytes.data()))
            return reject();
        return true;
    }

    AxisPlan xplan;
    AxisPlan yplan;
    const bool use_fast_h = (src.width == dst_w)
        || (src.width == dst_w * 2)
        || (src.width == dst_w * 4)
        || (src.width * 3 == dst_w * 4 && (dst_w % 3) == 0)
        || (src.width * 3 == dst_w * 8 && (dst_w % 3) == 0);
    if (!use_fast_h && !build_axis_plan(src.width, dst_w, xplan))
        return reject();
    if (!build_axis_plan(src.height, dst_h, yplan))
        return reject();

    std::vector<std::uint8_t> hrow;
    std::vector<std::uint32_t> vacc;
    try {
        hrow.resize(static_cast<std::size_t>(dst_row));
        vacc.resize(static_cast<std::size_t>(dst_row));
    } catch (const std::bad_alloc&) {
        return reject();
    }

    int cached_sy = -1;

    for (int dy = 0; dy < dst_h; ++dy) {
        const AxisSpan ysp = yplan.spans[static_cast<std::size_t>(dy)];
        std::fill(vacc.begin(), vacc.end(), kFixedHalf);
        for (std::uint32_t k = 0; k < ysp.tap_count; ++k) {
            const AxisTap& yt = yplan.taps[ysp.tap_offset + k];
            if (cached_sy != yt.src_index) {
                const std::uint8_t* srow =
                    src.data.data() + static_cast<std::size_t>(yt.src_index) * static_cast<std::size_t>(src_stride);
                apply_horizontal_plan(srow, src.width, dst_w, xplan, hrow.data());
                cached_sy = yt.src_index;
            }
            const std::uint32_t wy = yt.weight;
            std::uint32_t* acc = vacc.data();
            const std::uint8_t* hr = hrow.data();
            for (int i = 0; i < dst_row; ++i)
                acc[i] += static_cast<std::uint32_t>(hr[i]) * wy;
        }
        std::uint8_t* drow =
            dst_bytes.data() + static_cast<std::size_t>(dy) * static_cast<std::size_t>(dst_row);
        const std::uint32_t* acc = vacc.data();
        for (int i = 0; i < dst_row; ++i)
            drow[i] = static_cast<std::uint8_t>(acc[i] >> kFixedShift);
    }

    return true;
}

} // namespace pm::video
