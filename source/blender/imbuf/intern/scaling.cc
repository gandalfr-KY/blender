/* SPDX-FileCopyrightText: 2001-2002 NaN Holding BV. All rights reserved.
 * SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup imbuf
 */

#include "BLI_array.hh"
#include "BLI_math_interp.hh"
#include "BLI_math_vector.hh"
#include "BLI_simd_vec.hh"
#include "BLI_system.h"
#include "BLI_task.hh"
#include "BLI_utildefines.h"

#include "MEM_guardedalloc.h"

#include "IMB_filter.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"
#include "IMB_metadata.hh"

#include "BLI_sys_types.h" /* for intptr_t support */

namespace blender {

static inline float4 load_pixel(const uchar4 *ptr)
{
  return float4(ptr[0]);
}
static inline float4 load_pixel(const float *ptr)
{
  return float4(ptr[0]);
}
static inline float4 load_pixel(const float2 *ptr)
{
  return float4(ptr[0], 0.0f, 1.0f);
}
static inline float4 load_pixel(const float3 *ptr)
{
  return float4(ptr[0], 1.0f);
}
static inline float4 load_pixel(const float4 *ptr)
{
  return float4(ptr[0]);
}
static inline void store_pixel(float4 pix, uchar4 *ptr)
{
  *ptr = uchar4(math::round(pix));
}
static inline void store_pixel(float4 pix, float *ptr)
{
  *ptr = pix.x;
}
static inline void store_pixel(float4 pix, float2 *ptr)
{
  memcpy(reinterpret_cast<void *>(ptr), &pix, sizeof(*ptr));
}
static inline void store_pixel(float4 pix, float3 *ptr)
{
  memcpy(reinterpret_cast<void *>(ptr), &pix, sizeof(*ptr));
}
static inline void store_pixel(float4 pix, float4 *ptr)
{
  *ptr = pix;
}

template<typename BufferT, typename Fn>
static void to_static_pixel_type(const BufferT *src_buffer,
                                 const int channels,
                                 BufferT *dst_buffer,
                                 const Fn &fn)
{
  if constexpr (std::is_same_v<BufferT, uchar>) {
    fn(reinterpret_cast<const uchar4 *>(src_buffer), reinterpret_cast<uchar4 *>(dst_buffer));
  }
  else {
    if (channels == 1) {
      fn(src_buffer, dst_buffer);
    }
    else if (channels == 2) {
      const float2 *src = reinterpret_cast<const float2 *>(src_buffer);
      fn(src, reinterpret_cast<float2 *>(dst_buffer));
    }
    else if (channels == 3) {
      const float3 *src = reinterpret_cast<const float3 *>(src_buffer);
      fn(src, reinterpret_cast<float3 *>(dst_buffer));
    }
    else if (channels == 4) {
      const float4 *src = reinterpret_cast<const float4 *>(src_buffer);
      fn(src, reinterpret_cast<float4 *>(dst_buffer));
    }
  }
}

#ifdef WITH_IMBUF_AVX2
namespace imbuf::detail {
int scale_up_row_avx2(const uchar4 *a, const uchar4 *b, float weight, uchar4 *dst, int width);
int scale_up_row_avx2(const float4 *a, const float4 *b, float weight, float4 *dst, int width);
int scale_down_row_avx2(const uchar4 *previous, const uchar4 *full, const uchar4 *last,
                        int count, float sample, float fraction, float inverse,
                        uchar4 *dst, int width);
int scale_down_row_avx2(const float4 *previous, const float4 *full, const float4 *last,
                        int count, float sample, float fraction, float inverse,
                        float4 *dst, int width);
}  // namespace imbuf::detail
#endif

using ScaleVector = simd::SimdFloat4;

template<typename T> static ScaleVector load_scale_vector(const T *src)
{
#if BLI_HAVE_SSE2 || defined(_M_X64)
  if constexpr (std::is_same_v<T, uchar4>) {
    int packed;
    memcpy(&packed, src, sizeof(packed));
    const __m128i zero = _mm_setzero_si128();
    const __m128i words = _mm_unpacklo_epi8(_mm_cvtsi32_si128(packed), zero);
    return {_mm_cvtepi32_ps(_mm_unpacklo_epi16(words, zero))};
  }
  if constexpr (std::is_same_v<T, float4>) {
    return ScaleVector::loadu(&src->x);
  }
#endif
  const float4 pixel = load_pixel(src);
  return ScaleVector::loadu(&pixel.x);
}

template<typename T> static void store_scale_vector(ScaleVector value, T *dst)
{
#if BLI_HAVE_SSE2 || defined(_M_X64)
  if constexpr (std::is_same_v<T, uchar4>) {
    /* Compare the fractional part so values immediately below a half stay below it. */
    const __m128i whole = _mm_cvttps_epi32(value.value);
    const __m128 fraction = _mm_sub_ps(value.value, _mm_cvtepi32_ps(whole));
    const __m128i rounded = _mm_sub_epi32(
        whole, _mm_castps_si128(_mm_cmpge_ps(fraction, _mm_set1_ps(0.5f))));
    const __m128i words = _mm_packs_epi32(rounded, rounded);
    const int packed = _mm_cvtsi128_si32(_mm_packus_epi16(words, words));
    memcpy(dst, &packed, sizeof(packed));
    return;
  }
  if constexpr (std::is_same_v<T, float4>) {
    value.storeu(&dst->x);
    return;
  }
#endif
  float4 pixel;
  value.storeu(&pixel.x);
  store_pixel(pixel, dst);
}

template<typename BufferT>
static void scale_down_x_func(const BufferT *src_buffer,
                              const int2 src_size,
                              const int channels,
                              BufferT *dst_buffer,
                              const int2 dst_size,
                              bool threaded)
{
  const int newx = dst_size.x;
  const int ibufx = src_size.x;
  const int ibufy = src_size.y;
  to_static_pixel_type(src_buffer, channels, dst_buffer, [&]<typename T>(const T *src, T *dst) {
    const float add = (ibufx - 0.01f) / newx;
    const float inv_add = 1.0f / add;

    const int grain_size = threaded ? 32 : ibufy;
    threading::parallel_for(IndexRange(ibufy), grain_size, [&](IndexRange range) {
      for (const int y : range) {
        const T *src_ptr = src + (int64_t(y) * ibufx);
        const T *src_end = src_ptr + ibufx;
        T *dst_ptr = dst + (int64_t(y) * newx);
        float sample = 0.0f;
        auto val = ScaleVector::set1(0.0f);

        for (int x = 0; x < newx; x++) {
          auto nval = val.mul(ScaleVector::set1(-1.0f)).mul(ScaleVector::set1(sample));
          sample += add;
          while (sample >= 1.0f && src_ptr < src_end) {
            sample -= 1.0f;
            nval = nval.add(load_scale_vector(src_ptr));
            src_ptr++;
          }

          /* Rounding can exhaust the source before the fractional sample. */
          val = ScaleVector::set1(0.0f);
          if (src_ptr < src_end) {
            val = load_scale_vector(src_ptr++);
          }
          else {
            sample = 0.0f;
          }

          const auto pixel = nval.add(ScaleVector::set1(sample).mul(val));
          store_scale_vector(pixel.mul(ScaleVector::set1(inv_add)), dst_ptr);
          dst_ptr++;

          sample -= 1.0f;
        }
      }
    });
  });
}

template<typename BufferT>
static void scale_down_y_func(const BufferT *src_buffer,
                              const int2 src_size,
                              const int channels,
                              BufferT *dst_buffer,
                              const int2 dst_size,
                              bool threaded)
{
  const int newy = dst_size.y;
  const int ibufx = src_size.x;
  const int ibufy = src_size.y;
  to_static_pixel_type(src_buffer, channels, dst_buffer, [&]<typename T>(const T *src, T *dst) {
    const float add = (ibufy - 0.01f) / newy;
    const float inv_add = 1.0f / add;

    struct Row {
      int first_full;
      int last;
      float sample;
      float fraction;
    };
    Array<Row> rows(newy);
    int src_row = 0;
    float sample = 0.0f;
    for (Row &row : rows) {
      row.first_full = src_row;
      row.sample = sample;
      sample += add;
      while (sample >= 1.0f && src_row < ibufy) {
        sample -= 1.0f;
        src_row++;
      }
      row.last = src_row;
      row.fraction = 0.0f;
      if (src_row < ibufy) {
        src_row++;
        row.fraction = sample;
      }
      sample = row.fraction - 1.0f;
    }

#ifdef WITH_IMBUF_AVX2
    [[maybe_unused]] const bool use_avx2 =
        (std::is_same_v<T, uchar4> || std::is_same_v<T, float4>) && BLI_cpu_support_avx2();
#endif
    threading::parallel_for(IndexRange(newy), threaded ? 8 : newy, [&](IndexRange range) {
      for (const int y : range) {
        const Row &row = rows[y];
        const T *full = src + int64_t(row.first_full) * ibufx;
        const T *previous = y == 0 ? nullptr : full - ibufx;
        const T *last = row.last < ibufy ? src + int64_t(row.last) * ibufx : nullptr;
        const int full_count = row.last - row.first_full;
        T *out = dst + int64_t(y) * ibufx;
        int x = 0;
#ifdef WITH_IMBUF_AVX2
        if constexpr (std::is_same_v<T, uchar4> || std::is_same_v<T, float4>) {
          if (use_avx2) {
            x = imbuf::detail::scale_down_row_avx2(previous, full, last,
                                                  full_count, row.sample,
                                                  row.fraction, inv_add, out, ibufx);
          }
        }
#endif
        const auto weight = ScaleVector::set1(row.sample);
        const auto fraction = ScaleVector::set1(row.fraction);
        const auto inverse = ScaleVector::set1(inv_add);
        for (; x < ibufx; x++) {
          const auto prev = previous ? load_scale_vector(previous + x) : ScaleVector::set1(0.0f);
          auto sum = weight.mul(prev.mul(ScaleVector::set1(-1.0f)));
          for (int i = 0; i < full_count; i++) {
            sum = sum.add(load_scale_vector(full + int64_t(i) * ibufx + x));
          }
          if (last) {
            sum = sum.add(fraction.mul(load_scale_vector(last + x)));
          }
          store_scale_vector(sum.mul(inverse), out + x);
        }
      }
    });
  });
}

template<typename BufferT>
static void scale_up_x_func(const BufferT *src_buffer,
                            const int2 src_size,
                            const int channels,
                            BufferT *dst_buffer,
                            const int2 dst_size,
                            bool threaded)
{
  const int newx = dst_size.x;
  const int ibufx = src_size.x;
  const int ibufy = src_size.y;
  to_static_pixel_type(src_buffer, channels, dst_buffer, [&]<typename T>(const T *src, T *dst) {
    const float add = (ibufx - 0.001f) / newx;
    /* Special case: source is 1px wide (see #70356). */
    if (UNLIKELY(ibufx == 1)) {
      for (int y = ibufy; y > 0; y--) {
        for (int x = newx; x > 0; x--) {
          *dst = *src;
          dst++;
        }
        src++;
      }
    }
    else {
      const int grain_size = threaded ? 32 : ibufy;
      threading::parallel_for(IndexRange(ibufy), grain_size, [&](IndexRange range) {
        for (const int y : range) {
          float sample = -0.5f + add * 0.5f;
          int next = 1;
          const T *src_ptr = src + (int64_t(y) * ibufx);
          T *dst_ptr = dst + (int64_t(y) * newx);
          auto val = load_scale_vector(src_ptr);
          auto nval = load_scale_vector(src_ptr + 1);
          auto diff = nval.sub(val);
          for (int x = 0; x < newx; x++) {
            if (sample >= 1.0f) {
              sample -= 1.0f;
              val = nval;
              next = std::min(next + 1, ibufx - 1);
              nval = load_scale_vector(src_ptr + next);
              diff = nval.sub(val);
            }
            store_scale_vector(val.add(ScaleVector::set1(math::max(sample, 0.0f)).mul(diff)), dst_ptr);
            dst_ptr++;
            sample += add;
          }
        }
      });
    }
  });
}

template<typename BufferT>
static void scale_up_y_func(const BufferT *src_buffer,
                            const int2 src_size,
                            const int channels,
                            BufferT *dst_buffer,
                            const int2 dst_size,
                            bool threaded)
{
  const int newy = dst_size.y;
  const int ibufx = src_size.x;
  const int ibufy = src_size.y;
  to_static_pixel_type(src_buffer, channels, dst_buffer, [&]<typename T>(const T *src, T *dst) {
    const float add = (ibufy - 0.001f) / newy;
    /* Special case: source is 1px high (see #70356). */
    if (UNLIKELY(ibufy == 1)) {
      for (int y = newy; y > 0; y--) {
        memcpy(reinterpret_cast<void *>(dst), src, sizeof(T) * ibufx);
        dst += ibufx;
      }
    }
    else {
      struct Row {
        int first;
        int second;
        float weight;
      };
      Array<Row> rows(newy);
      float sample = -0.5f + add * 0.5f;
      int row = 0;
      for (Row &entry : rows) {
        if (sample >= 1.0f) {
          sample -= 1.0f;
          row = std::min(row + 1, ibufy - 1);
        }
        entry = {row, std::min(row + 1, ibufy - 1), math::max(sample, 0.0f)};
        sample += add;
      }
#ifdef WITH_IMBUF_AVX2
      [[maybe_unused]] const bool use_avx2 =
          (std::is_same_v<T, uchar4> || std::is_same_v<T, float4>) && BLI_cpu_support_avx2();
#endif
      threading::parallel_for(IndexRange(newy), threaded ? 8 : newy, [&](IndexRange range) {
        for (const int y : range) {
          const Row &entry = rows[y];
          const T *a = src + int64_t(entry.first) * ibufx;
          const T *b = src + int64_t(entry.second) * ibufx;
          T *out = dst + int64_t(y) * ibufx;
          int x = 0;
#ifdef WITH_IMBUF_AVX2
          if constexpr (std::is_same_v<T, uchar4> || std::is_same_v<T, float4>) {
            if (use_avx2) {
              x = imbuf::detail::scale_up_row_avx2(a, b, entry.weight, out, ibufx);
            }
          }
#endif
          const auto weight = ScaleVector::set1(entry.weight);
          for (; x < ibufx; x++) {
            const auto value = load_scale_vector(a + x);
            store_scale_vector(value.add(weight.mul(load_scale_vector(b + x).sub(value))),
                               out + x);
          }
        }
      });
    }
  });
}

template<typename BufferT>
static void imb_scale_box(const BufferT *src_buffer,
                          const int2 src_size,
                          const int channels,
                          BufferT *dst_buffer,
                          const int2 dst_size,
                          const bool threaded)
{
  BufferT *tmp_buffer = MEM_new_array_uninitialized<BufferT>(
      int64_t(channels) * dst_size.x * src_size.y, __func__);
  if (dst_size.x < src_size.x) {
    scale_down_x_func(
        src_buffer, src_size, channels, tmp_buffer, int2(dst_size.x, src_size.y), threaded);
  }
  else {
    scale_up_x_func(
        src_buffer, src_size, channels, tmp_buffer, int2(dst_size.x, src_size.y), threaded);
  }

  if (dst_size.y < src_size.y) {
    scale_down_y_func(
        tmp_buffer, int2(dst_size.x, src_size.y), channels, dst_buffer, dst_size, threaded);
  }
  else {
    scale_up_y_func(
        tmp_buffer, int2(dst_size.x, src_size.y), channels, dst_buffer, dst_size, threaded);
  }

  MEM_delete(tmp_buffer);
}

void IMB_scale_box(const float *src_buffer,
                   const int2 src_size,
                   const int channels,
                   float *dst_buffer,
                   const int2 dst_size,
                   const bool threaded)
{
  imb_scale_box(src_buffer, src_size, channels, dst_buffer, dst_size, threaded);
}

void IMB_scale_box(const uchar *src_buffer,
                   const int2 src_size,
                   const int channels,
                   uchar *dst_buffer,
                   const int2 dst_size,
                   const bool threaded)
{
  imb_scale_box(src_buffer, src_size, channels, dst_buffer, dst_size, threaded);
}

template<typename T>
static void scale_nearest(
    const T *src, T *dst, const int2 src_size, const int2 dst_size, IndexRange y_range)
{
  const int ibufx = src_size.x;
  const int ibufy = src_size.y;
  const int newx = dst_size.x;
  const int newy = dst_size.y;
  /* Nearest sample scaling. Step through pixels in fixed point coordinates. */
  constexpr int FRAC_BITS = 16;
  int64_t stepx = ((int64_t(ibufx) << FRAC_BITS) + newx / 2) / newx;
  int64_t stepy = ((int64_t(ibufy) << FRAC_BITS) + newy / 2) / newy;
  int64_t posy = y_range.first() * stepy;
  dst += y_range.first() * newx;
  for (const int y : y_range) {
    UNUSED_VARS(y);
    const T *row = src + (posy >> FRAC_BITS) * ibufx;
    int64_t posx = 0;
    for (int x = 0; x < newx; x++, posx += stepx) {
      *dst = row[posx >> FRAC_BITS];
      dst++;
    }
    posy += stepy;
  }
}

template<typename BufferT>
static void scale_nearest_func(const BufferT *src_buffer,
                               const int2 src_size,
                               const int channels,
                               BufferT *dst_buffer,
                               const int2 dst_size,
                               bool threaded)
{
  const int grain_size = threaded ? 64 : dst_size.y;
  threading::parallel_for(IndexRange(dst_size.y), grain_size, [&](IndexRange y_range) {
    if constexpr (std::is_same_v<BufferT, uchar>) {
      const uchar4 *src = reinterpret_cast<const uchar4 *>(src_buffer);
      scale_nearest(src, reinterpret_cast<uchar4 *>(dst_buffer), src_size, dst_size, y_range);
    }
    else {
      if (channels == 1) {
        scale_nearest(src_buffer, dst_buffer, src_size, dst_size, y_range);
      }
      else if (channels == 2) {
        const float2 *src = reinterpret_cast<const float2 *>(src_buffer);
        scale_nearest(src, reinterpret_cast<float2 *>(dst_buffer), src_size, dst_size, y_range);
      }
      else if (channels == 3) {
        const float3 *src = reinterpret_cast<const float3 *>(src_buffer);
        scale_nearest(src, reinterpret_cast<float3 *>(dst_buffer), src_size, dst_size, y_range);
      }
      else if (channels == 4) {
        const float4 *src = reinterpret_cast<const float4 *>(src_buffer);
        scale_nearest(src, reinterpret_cast<float4 *>(dst_buffer), src_size, dst_size, y_range);
      }
    }
  });
}

template<typename BufferT>
static void scale_bilinear(const BufferT *src_buffer,
                           const int2 src_size,
                           const int channels,
                           BufferT *dst_buffer,
                           const int2 dst_size,
                           bool threaded)
{
  const int newx = dst_size.x;
  const int newy = dst_size.y;

  const int grain_size = threaded ? 32 : newy;
  threading::parallel_for(IndexRange(newy), grain_size, [&](IndexRange y_range) {
    float factor_x = float(src_size.x) / newx;
    float factor_y = float(src_size.y) / newy;

    for (const int y : y_range) {
      float v = (float(y) + 0.5f) * factor_y - 0.5f;
      for (int x = 0; x < newx; x++) {
        float u = (float(x) + 0.5f) * factor_x - 0.5f;
        int64_t offset = int64_t(y) * newx + x;
        if constexpr (std::is_same_v<BufferT, uchar>) {
          *reinterpret_cast<uchar4 *>(dst_buffer + offset * 4) = math::interpolate_bilinear_byte(
              src_buffer, src_size.x, src_size.y, u, v);
        }
        else {
          float *pixel = dst_buffer + channels * offset;
          math::interpolate_bilinear_fl(src_buffer, pixel, src_size.x, src_size.y, channels, u, v);
        }
      }
    }
  });
}

bool IMB_scale(ImBuf *ibuf, const int2 new_size, IMBScaleFilter filter, bool threaded)
{
  BLI_assert_msg(new_size.x > 0 && new_size.y > 0,
                 "Images must be at least 1 on both dimensions!");
  if (ibuf == nullptr) {
    return false;
  }
  const int2 src_size = int2(ibuf->x, ibuf->y);
  if (src_size == new_size) {
    return false;
  }

  const ColorSpace *float_colorspace = ibuf->float_buffer.colorspace;
  const ColorSpace *byte_colorspace = ibuf->byte_buffer.colorspace;

  switch (filter) {
    case IMBScaleFilter::Nearest: {
      if (const float *src = ibuf->float_data()) {
        float *dst = MEM_new_array_uninitialized<float>(
            size_t(ibuf->channels) * new_size.x * new_size.y, __func__);
        scale_nearest_func(src, src_size, ibuf->channels, dst, new_size, threaded);
        ibuf->assign_float_data(dst);
      }
      if (const uchar *src = ibuf->byte_data()) {
        uchar *dst = MEM_new_array_uninitialized<uchar>(size_t(new_size.x) * new_size.y * 4,
                                                        __func__);
        scale_nearest_func(src, src_size, 4, dst, new_size, threaded);
        ibuf->assign_byte_data(dst);
      }
      break;
    }
    case IMBScaleFilter::Bilinear: {
      if (const float *src = ibuf->float_data()) {
        float *dst = MEM_new_array_uninitialized<float>(
            size_t(ibuf->channels) * new_size.x * new_size.y, __func__);
        scale_bilinear(src, src_size, ibuf->channels, dst, new_size, threaded);
        ibuf->assign_float_data(dst);
      }
      if (const uchar *src = ibuf->byte_data()) {
        uchar *dst = MEM_new_array_uninitialized<uchar>(size_t(new_size.x) * new_size.y * 4,
                                                        __func__);
        scale_bilinear(src, src_size, 4, dst, new_size, threaded);
        ibuf->assign_byte_data(dst);
      }
      break;
    }
    case IMBScaleFilter::Box: {
      if (const float *src = ibuf->float_data()) {
        float *dst = MEM_new_array_uninitialized<float>(
            size_t(ibuf->channels) * new_size.x * new_size.y, __func__);
        imb_scale_box(src, src_size, ibuf->channels, dst, new_size, threaded);
        ibuf->assign_float_data(dst);
      }
      if (const uchar *src = ibuf->byte_data()) {
        uchar *dst = MEM_new_array_uninitialized<uchar>(size_t(new_size.x) * new_size.y * 4,
                                                        __func__);
        imb_scale_box(src, src_size, 4, dst, new_size, threaded);
        ibuf->assign_byte_data(dst);
      }
      break;
    }
  }
  ibuf->float_buffer.colorspace = float_colorspace;
  ibuf->byte_buffer.colorspace = byte_colorspace;
  ibuf->x = new_size.x;
  ibuf->y = new_size.y;
  return true;
}

ImBuf *IMB_scale_into_new(const ImBuf *ibuf,
                          const int2 new_size,
                          IMBScaleFilter filter,
                          bool threaded)
{
  BLI_assert_msg(new_size.x > 0 && new_size.y > 0,
                 "Images must be at least 1 on both dimensions!");
  if (ibuf == nullptr) {
    return nullptr;
  }
  /* Size same as source: just copy source image. */
  const int2 src_size = int2(ibuf->x, ibuf->y);
  if (src_size == new_size) {
    ImBuf *dst = IMB_dupImBuf(ibuf);
    IMB_metadata_copy(dst, ibuf);
    return dst;
  }

  /* Allocate destination buffers. */
  ImBufFlags flags = ImBufFlags::UninitializedPixels;
  if (ibuf->byte_data()) {
    flags |= ImBufFlags::ByteData;
  }
  if (ibuf->float_data()) {
    flags |= ImBufFlags::FloatData;
  }
  ImBuf *dst = IMB_allocImBuf(new_size.x, new_size.y, flags);
  dst->color_mode = ibuf->color_mode;
  dst->channels = ibuf->channels;
  IMB_metadata_copy(dst, ibuf);
  uchar *dst_byte = dst->byte_data_for_write();
  float *dst_float = dst->float_data_for_write();
  if (dst_byte == nullptr && dst_float == nullptr) {
    IMB_freeImBuf(dst);
    return nullptr;
  }

  switch (filter) {
    case IMBScaleFilter::Nearest: {
      if (const float *src = ibuf->float_data()) {
        scale_nearest_func(src, src_size, ibuf->channels, dst_float, new_size, threaded);
      }
      if (const uchar *src = ibuf->byte_data()) {
        scale_nearest_func(src, src_size, 4, dst_byte, new_size, threaded);
      }
      break;
    }
    case IMBScaleFilter::Bilinear: {
      if (const float *src = ibuf->float_data()) {
        scale_bilinear(src, src_size, ibuf->channels, dst_float, new_size, threaded);
      }
      if (const uchar *src = ibuf->byte_data()) {
        scale_bilinear(src, src_size, 4, dst_byte, new_size, threaded);
      }
      break;
    }
    case IMBScaleFilter::Box: {
      if (const float *src = ibuf->float_data()) {
        imb_scale_box(src, src_size, ibuf->channels, dst_float, new_size, threaded);
      }
      if (const uchar *src = ibuf->byte_data()) {
        imb_scale_box(src, src_size, 4, dst_byte, new_size, threaded);
      }
      break;
    }
  }

  dst->byte_buffer.colorspace = ibuf->byte_buffer.colorspace;
  dst->float_buffer.colorspace = ibuf->float_buffer.colorspace;

  return dst;
}

}  // namespace blender
