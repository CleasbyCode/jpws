/* stb_image_resize2 - v2.50 (trimmed subset for jpws)

   Original library by Jeff Roberts (v2) and Jorge L Rodriguez
   http://github.com/nothings/stb

   Altered/trimmed source version for jpws: retains only the 3-channel RGB
   8-bit sRGB (STBIR_RGB + STBIR_TYPE_UINT8_SRGB), clamped-edge, single-split
   Mitchell downsampling gather path (1 <= output < input <= 8192 on both axes)
   with SSE2/AVX/AVX2/AVX-512/NEON/scalar SIMD, L2 column slicing, 4K alias
   skewing, and exact rational polyphase sharing. Produces bit-for-bit identical
   output to upstream v2.50 on all supported inputs.

   LICENSE
     See end of file for license information.
*/

#ifndef STBIR_INCLUDE_STB_IMAGE_RESIZE2_H
#define STBIR_INCLUDE_STB_IMAGE_RESIZE2_H

#include <stddef.h>
#include <stdint.h>

typedef uint8_t  stbir_uint8;
typedef uint16_t stbir_uint16;
typedef uint32_t stbir_uint32;
typedef uint64_t stbir_uint64;
typedef int64_t  stbir_int64;

#ifndef stbir_real
#define stbir_real double
#endif

#ifndef STBIRDEF
#ifdef STB_IMAGE_RESIZE_STATIC
#define STBIRDEF static
#else
#ifdef __cplusplus
#define STBIRDEF extern "C"
#else
#define STBIRDEF extern
#endif
#endif
#endif

typedef enum
{
  STBIR_RGB = 3
} stbir_pixel_layout;

typedef enum
{
  STBIR_TYPE_UINT8_SRGB = 1
} stbir_datatype;

typedef struct STBIR_RESIZE
{
  void * user_data;
  void const * input_pixels;
  int input_w, input_h;
  void * output_pixels;
  int output_w, output_h;
  stbir_int64 input_stride_in_bytes;
  stbir_int64 output_stride_in_bytes;
  stbir_pixel_layout pixel_layout;
  stbir_datatype data_type;
} STBIR_RESIZE;

STBIRDEF void stbir_resize_init( STBIR_RESIZE * resize,
                                 const void *input_pixels,  int input_w,  int input_h, stbir_int64 input_stride_in_bytes,
                                       void *output_pixels, int output_w, int output_h, stbir_int64 output_stride_in_bytes,
                                 stbir_pixel_layout pixel_layout, stbir_datatype data_type );

STBIRDEF void stbir_set_user_data( STBIR_RESIZE * resize, void * user_data );

STBIRDEF int stbir_resize_extended( STBIR_RESIZE * resize );

#endif // STBIR_INCLUDE_STB_IMAGE_RESIZE2_H

#if defined(STB_IMAGE_RESIZE_IMPLEMENTATION) || defined(STB_IMAGE_RESIZE2_IMPLEMENTATION)

#include <string.h>

#ifndef STBIR_ASSERT
#include <assert.h>
#define STBIR_ASSERT(x) assert(x)
#endif

#ifndef STBIR_MALLOC
#include <stdlib.h>
#define STBIR_MALLOC(size,user_data) ((void)(user_data), malloc(size))
#define STBIR_FREE(ptr,user_data)    ((void)(user_data), free(ptr))
#endif

#define stbir__inline __inline__

#if defined(__has_feature)
  #if __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
    #ifndef STBIR__SEPARATE_ALLOCATIONS
      #define STBIR__SEPARATE_ALLOCATIONS
    #endif
  #endif
#endif

#if defined(__SANITIZE_ADDRESS__)
  #ifndef STBIR__SEPARATE_ALLOCATIONS
    #define STBIR__SEPARATE_ALLOCATIONS
  #endif
#endif

// Turn off automatic FMA contraction to keep SIMD and scalar bit-identical
// unless STBIR_USE_FMA is explicitly requested.
#ifndef STBIR_DONT_CHANGE_FP_CONTRACT
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("fp-contract=off")
#else
#pragma STDC FP_CONTRACT OFF
#endif
#endif

#define STBIR__UNUSED(v) (void)sizeof(v)

#define STBIR__CHANNELS 3
#define STBIR_FORCE_GATHER_FILTER_SCANLINES_AMOUNT 128
#define STBIR_INPUT_CALLBACK_PADDING 16

#define STBIR__MAX_DIMENSION 8192

typedef struct
{
  int n0;
  int n1;
} stbir__contributors;

typedef struct
{
  int lowest;
  int highest;
  int widest;
} stbir__filter_extent_info;

typedef struct stbir__scale_info
{
  int input_full_size;
  int output_sub_size;
  stbir_real scale;
  stbir_real inv_scale;
  stbir_uint32 scale_numerator, scale_denominator;
  stbir_real tap_scale_out;
} stbir__scale_info;

typedef struct
{
  stbir__contributors * contributors;
  float * coefficients;
  stbir__scale_info scale_info;
  int coefficient_width;
  int entry_floats;

  int shared_period;
  int shared_prologue;
  int shared_epilogue;
  int shared_block_n0;
  int shared_block_shift;
  int shared_epilogue_n0;

  int filter_pixel_width;
  int filter_pixel_margin;
  int num_contributors;
  size_t contributors_size;
  size_t coefficients_size;
  stbir__filter_extent_info extent_info;
} stbir__sampler;

typedef struct
{
  int advance;
  int width;
  float coefficients[1];
} stbir__column_entry;

typedef struct
{
  int x0;
  int width;
  int in_n0, in_n1;
  int first_n0;
} stbir__column_slice;

typedef struct
{
  float * decode_buffer;
  int ring_buffer_first_scanline;
  int ring_buffer_last_scanline;
  int ring_buffer_begin_index;
  #ifdef STBIR__SEPARATE_ALLOCATIONS
    float ** ring_buffers;
  #else
    float * ring_buffer;
  #endif
  float * vertical_buffer;
  void * decode_buffer_alloc;
  void * ring_buffer_alloc;
  void * vertical_buffer_alloc;
} stbir__per_split_info;

typedef void stbir__horizontal_gather_channels_func( float * output_buffer, unsigned int output_sub_size,
  float const * decode_buffer, stbir__column_entry const * column, int entry_stride );

typedef struct stbir__info
{
  stbir__sampler horizontal;
  stbir__sampler vertical;

  void const * input_data;
  void * output_data;

  stbir_int64 input_stride_bytes;
  stbir_int64 output_stride_bytes;
  size_t ring_buffer_length_bytes;
  int ring_buffer_num_entries;
  int alloc_ring_buffer_num_entries;

  void * user_data;
  stbir__contributors conservative_extents;

  void * alloced_mem;
  stbir__per_split_info split;
  stbir__column_slice * column_slices;
  int num_column_slices;

  stbir__horizontal_gather_channels_func * horizontal_gather_channels;
  stbir__horizontal_gather_channels_func * horizontal_gather_period1;

  int vertical_first;
} stbir__info;

#define stbir__renorm_tolerance         ( (stbir_real)1.0 / ( 1 << 26 ) )
#define stbir__too_small_coefficient    ( (stbir_real)1.0 / ( 1 << 26 ) )
#define stbir__too_small_coefficient_sum ( (stbir_real)1.0 / ( 1 << 16 ) )

static const float stbir__srgb_uchar_to_linear_float[256] = {
  0.000000f, 0.000304f, 0.000607f, 0.000911f, 0.001214f, 0.001518f, 0.001821f, 0.002125f, 0.002428f, 0.002732f, 0.003035f,
  0.003347f, 0.003677f, 0.004025f, 0.004391f, 0.004777f, 0.005182f, 0.005605f, 0.006049f, 0.006512f, 0.006995f, 0.007499f,
  0.008023f, 0.008568f, 0.009134f, 0.009721f, 0.010330f, 0.010960f, 0.011612f, 0.012286f, 0.012983f, 0.013702f, 0.014444f,
  0.015209f, 0.015996f, 0.016807f, 0.017642f, 0.018500f, 0.019382f, 0.020289f, 0.021219f, 0.022174f, 0.023153f, 0.024158f,
  0.025187f, 0.026241f, 0.027321f, 0.028426f, 0.029557f, 0.030713f, 0.031896f, 0.033105f, 0.034340f, 0.035601f, 0.036889f,
  0.038204f, 0.039546f, 0.040915f, 0.042311f, 0.043735f, 0.045186f, 0.046665f, 0.048172f, 0.049707f, 0.051269f, 0.052861f,
  0.054480f, 0.056128f, 0.057805f, 0.059511f, 0.061246f, 0.063010f, 0.064803f, 0.066626f, 0.068478f, 0.070360f, 0.072272f,
  0.074214f, 0.076185f, 0.078187f, 0.080220f, 0.082283f, 0.084376f, 0.086500f, 0.088656f, 0.090842f, 0.093059f, 0.095307f,
  0.097587f, 0.099899f, 0.102242f, 0.104616f, 0.107023f, 0.109462f, 0.111932f, 0.114435f, 0.116971f, 0.119538f, 0.122139f,
  0.124772f, 0.127438f, 0.130136f, 0.132868f, 0.135633f, 0.138432f, 0.141263f, 0.144128f, 0.147027f, 0.149960f, 0.152926f,
  0.155926f, 0.158961f, 0.162029f, 0.165132f, 0.168269f, 0.171441f, 0.174647f, 0.177888f, 0.181164f, 0.184475f, 0.187821f,
  0.191202f, 0.194618f, 0.198069f, 0.201556f, 0.205079f, 0.208637f, 0.212231f, 0.215861f, 0.219526f, 0.223228f, 0.226966f,
  0.230740f, 0.234551f, 0.238398f, 0.242281f, 0.246201f, 0.250158f, 0.254152f, 0.258183f, 0.262251f, 0.266356f, 0.270498f,
  0.274677f, 0.278894f, 0.283149f, 0.287441f, 0.291771f, 0.296138f, 0.300544f, 0.304987f, 0.309469f, 0.313989f, 0.318547f,
  0.323143f, 0.327778f, 0.332452f, 0.337164f, 0.341914f, 0.346704f, 0.351533f, 0.356400f, 0.361307f, 0.366253f, 0.371238f,
  0.376262f, 0.381326f, 0.386430f, 0.391573f, 0.396755f, 0.401978f, 0.407240f, 0.412543f, 0.417885f, 0.423268f, 0.428691f,
  0.434154f, 0.439657f, 0.445201f, 0.450786f, 0.456411f, 0.462077f, 0.467784f, 0.473532f, 0.479320f, 0.485150f, 0.491021f,
  0.496933f, 0.502887f, 0.508881f, 0.514918f, 0.520996f, 0.527115f, 0.533276f, 0.539480f, 0.545725f, 0.552011f, 0.558340f,
  0.564712f, 0.571125f, 0.577581f, 0.584078f, 0.590619f, 0.597202f, 0.603827f, 0.610496f, 0.617207f, 0.623960f, 0.630757f,
  0.637597f, 0.644480f, 0.651406f, 0.658375f, 0.665387f, 0.672443f, 0.679543f, 0.686685f, 0.693872f, 0.701102f, 0.708376f,
  0.715694f, 0.723055f, 0.730461f, 0.737911f, 0.745404f, 0.752942f, 0.760525f, 0.768151f, 0.775822f, 0.783538f, 0.791298f,
  0.799103f, 0.806952f, 0.814847f, 0.822786f, 0.830770f, 0.838799f, 0.846873f, 0.854993f, 0.863157f, 0.871367f, 0.879622f,
  0.887923f, 0.896269f, 0.904661f, 0.913099f, 0.921582f, 0.930111f, 0.938686f, 0.947307f, 0.955974f, 0.964686f, 0.973445f,
  0.982251f, 0.991102f, 1.0f
};

typedef union
{
  unsigned int u;
  float f;
} stbir__FP32;

// From https://gist.github.com/rygorous/2203834
#define STBIR__SRGB8_TAB4_BIAS ((127-13)*8)
#define STBIR__SRGB8_TAB4( index ) fp32_to_srgb8_tab4[ (ptrdiff_t)(index) - STBIR__SRGB8_TAB4_BIAS ]
static const stbir_uint32 fp32_to_srgb8_tab4[104] = {
  0x0073000d, 0x007a000d, 0x0080000d, 0x0087000d, 0x008d000d, 0x0094000d, 0x009a000d, 0x00a1000d,
  0x00a7001a, 0x00b4001a, 0x00c1001a, 0x00ce001a, 0x00da001a, 0x00e7001a, 0x00f4001a, 0x0101001a,
  0x010e0033, 0x01280033, 0x01410033, 0x015b0033, 0x01750033, 0x018f0033, 0x01a80033, 0x01c20033,
  0x01dc0067, 0x020f0067, 0x02430067, 0x02760067, 0x02aa0067, 0x02dd0067, 0x03110067, 0x03440067,
  0x037800ce, 0x03df00ce, 0x044600ce, 0x04ad00ce, 0x051400ce, 0x057b00c5, 0x05dd00bc, 0x063b00b5,
  0x06970158, 0x07420142, 0x07e30130, 0x087b0120, 0x090b0112, 0x09940106, 0x0a1700fc, 0x0a9500f2,
  0x0b0f01cb, 0x0bf401ae, 0x0ccb0195, 0x0d950180, 0x0e56016e, 0x0f0d015e, 0x0fbc0150, 0x10630143,
  0x11070264, 0x1238023e, 0x1357021d, 0x14660201, 0x156601e9, 0x165a01d3, 0x174401c0, 0x182401af,
  0x18fe0331, 0x1a9602fe, 0x1c1502d2, 0x1d7e02ad, 0x1ed4028d, 0x201a0270, 0x21520256, 0x227d0240,
  0x239f0443, 0x25c003fe, 0x27bf03c4, 0x29a10392, 0x2b6a0367, 0x2d1d0341, 0x2ebe031f, 0x304d0300,
  0x31d105b0, 0x34a80555, 0x37520507, 0x39d504c5, 0x3c37048b, 0x3e7c0458, 0x40a8042a, 0x42bd0401,
  0x44c20798, 0x488e071e, 0x4c1c06b6, 0x4f76065d, 0x52a50610, 0x55ac05cc, 0x5892058f, 0x5b590559,
  0x5e0c0a23, 0x631c0980, 0x67db08f6, 0x6c55087f, 0x70940818, 0x74a007bd, 0x787d076c, 0x7c330723,
};

static stbir__inline stbir_uint8 stbir__linear_to_srgb_uchar(float in)
{
  static const stbir__FP32 almostone = { 0x3f7fffff };
  static const stbir__FP32 minval = { (127-13) << 23 };
  stbir_uint32 tab, bias, scale, t;
  stbir__FP32 f;

  if (!(in > minval.f))
    return 0;
  if (in > almostone.f)
    return 255;

  f.f = in;
  tab = fp32_to_srgb8_tab4[(f.u - minval.u) >> 20];
  bias = (tab >> 16) << 9;
  scale = tab & 0xffff;

  t = (f.u >> 12) & 0xff;
  return (unsigned char) ((bias + scale*t) >> 16);
}

// =========================================================================
// SIMD detection & primitives (SSE2 / AVX / AVX2 / AVX-512 / ARM64 NEON)
// =========================================================================

#if ( defined(__x86_64__) || defined(__x86_64) || defined(__SSE2__) || defined(STBIR_SSE2) )
  #ifndef STBIR_SSE2
    #define STBIR_SSE2
  #endif
  #if ( defined(__AVX512F__) && defined(__AVX512BW__) && defined(__AVX512VL__) ) || defined(STBIR_AVX512)
    #ifdef STBIR_NO_AVX512
      #undef STBIR_AVX512
    #else
      #ifndef STBIR_AVX512
        #define STBIR_AVX512
      #endif
      #ifndef STBIR_AVX2
        #define STBIR_AVX2
      #endif
    #endif
  #endif
  #if defined(__AVX__) || defined(STBIR_AVX2)
    #ifndef STBIR_AVX
      #ifndef STBIR_NO_AVX
        #define STBIR_AVX
      #endif
    #endif
  #endif
  #if defined(__AVX2__) || defined(STBIR_AVX2)
    #ifndef STBIR_NO_AVX2
      #ifndef STBIR_AVX2
        #define STBIR_AVX2
      #endif
    #endif
  #endif
#endif

#if defined(__aarch64__) || defined(__arm64__)
  #define STBIR__ARM64
  #ifndef STBIR_NEON
    #define STBIR_NEON
  #endif
#endif

#if defined(__clang__)
  #define STBIR_STREAMOUT_PTR( star ) star __restrict__
  #define STBIR_NO_UNROLL( ptr ) __asm__ (""::"r"(ptr))
  #define STBIR_NO_UNROLL_LOOP_START _Pragma("clang loop unroll(disable)") _Pragma("clang loop vectorize(disable)")
  #define STBIR_NO_UNROLL_LOOP_START_INF_FOR STBIR_NO_UNROLL_LOOP_START
#elif defined(__GNUC__)
  #define STBIR_STREAMOUT_PTR( star ) star __restrict__
  #define STBIR_NO_UNROLL( ptr ) __asm__ (""::"r"(ptr))
  #if __GNUC__ >= 14
    #define STBIR_NO_UNROLL_LOOP_START _Pragma("GCC unroll 0") _Pragma("GCC novector")
  #else
    #define STBIR_NO_UNROLL_LOOP_START
  #endif
  #define STBIR_NO_UNROLL_LOOP_START_INF_FOR
#else
  #define STBIR_STREAMOUT_PTR( star ) star
  #define STBIR_NO_UNROLL( ptr )
  #define STBIR_NO_UNROLL_LOOP_START
  #define STBIR_NO_UNROLL_LOOP_START_INF_FOR
#endif

#ifdef STBIR_NO_SIMD
  #undef STBIR_SSE2
  #undef STBIR_AVX
  #undef STBIR_AVX2
  #undef STBIR_AVX512
  #undef STBIR_NEON
  #undef STBIR_SIMD
#else

#ifdef STBIR_SSE2
  #include <emmintrin.h>

  #define stbir__simdf __m128
  #define stbir__simdi __m128i

  #define stbir_simdi_castf( reg ) _mm_castps_si128(reg)
  #define stbir_simdf_casti( reg ) _mm_castsi128_ps(reg)

  #define stbir__simdf_load( reg, ptr )  (reg) = _mm_loadu_ps( (float const*)(ptr) )
  #define stbir__simdf_load1z( out, ptr ) (out) = _mm_load_ss( (float const*)(ptr) )
  #define stbir__simdf_load2( out, ptr )  (out) = _mm_castsi128_ps( _mm_loadl_epi64( (__m128i const*)(ptr) ) )
  #define stbir__simdf_load2z( out, ptr ) (out) = _mm_castsi128_ps( _mm_loadl_epi64( (__m128i const*)(ptr) ) )
  #define stbir__simdf_frep4( fvar ) _mm_set_ps1( fvar )

  #define stbir__simdf_store( ptr, reg )  _mm_storeu_ps( (float*)(ptr), reg )
  #define stbir__simdf_store1( ptr, reg ) _mm_store_ss( (float*)(ptr), reg )
  #define stbir__simdf_store2( ptr, reg ) _mm_storel_epi64( (__m128i*)(ptr), _mm_castps_si128(reg) )
  #define stbir__simdi_store( ptr, reg )  _mm_storeu_si128( (__m128i*)(ptr), reg )

  #define stbir__prefetch( ptr ) _mm_prefetch( (char const*)(ptr), _MM_HINT_T0 )

  #define stbir__simdf_add( out, reg0, reg1 ) (out) = _mm_add_ps( reg0, reg1 )
  #define stbir__simdf_mult( out, reg0, reg1 ) (out) = _mm_mul_ps( reg0, reg1 )
  #define stbir__simdf_mult_mem( out, reg, ptr ) (out) = _mm_mul_ps( reg, _mm_loadu_ps( (float const*)(ptr) ) )

  #ifdef STBIR_USE_FMA
  #include <immintrin.h>
  #define stbir__simdf_madd( out, add, mul1, mul2 ) (out) = _mm_fmadd_ps( mul1, mul2, add )
  #define stbir__simdf_madd_mem( out, add, mul, ptr ) (out) = _mm_fmadd_ps( mul, _mm_loadu_ps( (float const*)(ptr) ), add )
  #else
  #define stbir__simdf_madd( out, add, mul1, mul2 ) (out) = _mm_add_ps( add, _mm_mul_ps( mul1, mul2 ) )
  #define stbir__simdf_madd_mem( out, add, mul, ptr ) (out) = _mm_add_ps( add, _mm_mul_ps( mul, _mm_loadu_ps( (float const*)(ptr) ) ) )
  #endif

  #define stbir__simdf_min( out, reg0, reg1 ) (out) = _mm_min_ps( reg0, reg1 )
  #define stbir__simdf_max( out, reg0, reg1 ) (out) = _mm_max_ps( reg0, reg1 )

  #define stbir__simdf_0123ABCDto3ABx( out, reg0, reg1 ) (out)=_mm_castsi128_ps( _mm_shuffle_epi32( _mm_castps_si128( _mm_shuffle_ps( reg1,reg0, (0<<0) + (1<<2) + (2<<4) + (3<<6) )), (3<<0) + (0<<2) + (1<<4) + (2<<6) ) )
  #define stbir__simdf_0123ABCDto23Ax( out, reg0, reg1 ) (out)=_mm_castsi128_ps( _mm_shuffle_epi32( _mm_castps_si128( _mm_shuffle_ps( reg1,reg0, (0<<0) + (1<<2) + (2<<4) + (3<<6) )), (2<<0) + (3<<2) + (0<<4) + (1<<6) ) )
  #define stbir__simdf_swiz( reg, one, two, three, four ) _mm_castsi128_ps( _mm_shuffle_epi32( _mm_castps_si128( reg ), (one<<0) + (two<<2) + (three<<4) + (four<<6) ) )

  #define stbir__simdi_and( out, reg0, reg1 ) (out) = _mm_and_si128( reg0, reg1 )
  #define stbir__simdi_or( out, reg0, reg1 )  (out) = _mm_or_si128( reg0, reg1 )
  #define stbir__simdi_16madd( out, reg0, reg1 ) (out) = _mm_madd_epi16( reg0, reg1 )
  #define stbir__simdi_32shr( out, reg, imm ) (out) = _mm_srli_epi32( reg, imm )

  // All 3 RGB channels are independently sRGB-encoded, so x86 can load
  // 16 contiguous floats and pack directly without 4x4 transpose/interleave.
  #define stbir__simdf_load4_encode( o0, o1, o2, o3, ptr ) \
      stbir__simdf_load( o0, (ptr) );    \
      stbir__simdf_load( o1, (ptr)+4 );  \
      stbir__simdf_load( o2, (ptr)+8 );  \
      stbir__simdf_load( o3, (ptr)+12 );

  #define stbir__pack_and_store_16_u8( ptr, r0, r1, r2, r3 ) \
      r0 = _mm_packs_epi32( r0, r1 ); \
      r2 = _mm_packs_epi32( r2, r3 ); \
      r0 = _mm_packus_epi16( r0, r2 ); \
      stbir__simdi_store( ptr, r0 );

  #define STBIR__CONST_4_32i( v ) (long long)((((stbir_uint64)(stbir_uint32)(v))<<32)|((stbir_uint64)(stbir_uint32)(v))),(long long)((((stbir_uint64)(stbir_uint32)(v))<<32)|((stbir_uint64)(stbir_uint32)(v)))
  #define STBIR__CONST_4d_32i( v0, v1, v2, v3 ) (long long)((((stbir_uint64)(stbir_uint32)(v1))<<32)|((stbir_uint64)(stbir_uint32)(v0))),(long long)((((stbir_uint64)(stbir_uint32)(v3))<<32)|((stbir_uint64)(stbir_uint32)(v2)))
  #define STBIR__SIMDI_CONST(var, x) stbir__simdi var = { STBIR__CONST_4_32i(x) }
  #define STBIR__CONSTI(var) (var)

  #define STBIR_SIMD

  #ifdef STBIR_AVX
    #include <immintrin.h>
    #define STBIR_SIMD8
    #define stbir__simdf8 __m256
    #define stbir__simdf8_load( out, ptr ) (out) = _mm256_loadu_ps( (float const *)(ptr) )
    #define stbir__simdf8_store( ptr, out ) _mm256_storeu_ps( (float*)(ptr), out )
    #define stbir__simdf8_mult( out, a, b ) (out) = _mm256_mul_ps( (a), (b) )
    #define stbir__simdf8_mult_mem( out, reg, ptr ) (out) = _mm256_mul_ps( reg, _mm256_loadu_ps( (float const*)(ptr) ) )
    #define stbir__simdf8_add( out, a, b ) (out) = _mm256_add_ps( a, b )
    #define stbir__simdf8_add4halves( out, bot4, top8 ) (out) = _mm_add_ps( bot4, _mm256_extractf128_ps( top8, 1 ) )
    #define stbir__simdf8_frep8( fval ) _mm256_set1_ps( fval )
    #define stbir__simdf_load1rep4( out, ptr ) (out) = _mm_broadcast_ss( ptr )
    #define stbir__simdf8_load4b( out, ptr ) (out) = _mm256_broadcast_ps( (__m128 const *)(ptr) )

    static const __m256i stbir_00001111 = { STBIR__CONST_4d_32i( 0, 0, 0, 0 ), STBIR__CONST_4d_32i( 1, 1, 1, 1 ) };
    #define stbir__simdf8_0123to00001111( out, in ) (out) = _mm256_permutevar_ps( in, stbir_00001111 )

    static const __m256i stbir_22223333 = { STBIR__CONST_4d_32i( 2, 2, 2, 2 ), STBIR__CONST_4d_32i( 3, 3, 3, 3 ) };
    #define stbir__simdf8_0123to22223333( out, in ) (out) = _mm256_permutevar_ps( in, stbir_22223333 )

    #define stbir__simdf8_0123to2222( out, in ) (out) = stbir__simdf_swiz( _mm256_castps256_ps128(in), 2,2,2,2 )

    #ifdef STBIR_USE_FMA
    #define stbir__simdf8_madd( out, add, mul1, mul2 ) (out) = _mm256_fmadd_ps( mul1, mul2, add )
    #define stbir__simdf8_madd_mem( out, add, mul, ptr ) (out) = _mm256_fmadd_ps( mul, _mm256_loadu_ps( (float const*)(ptr) ), add )
    #define stbir__simdf8_madd_mem4( out, add, mul, ptr ) (out) = _mm256_fmadd_ps( _mm256_setr_m128( mul, _mm_setzero_ps() ), _mm256_setr_m128( _mm_loadu_ps( (float const*)(ptr) ), _mm_setzero_ps() ), add )
    #else
    #define stbir__simdf8_madd( out, add, mul1, mul2 ) (out) = _mm256_add_ps( add, _mm256_mul_ps( mul1, mul2 ) )
    #define stbir__simdf8_madd_mem( out, add, mul, ptr ) (out) = _mm256_add_ps( add, _mm256_mul_ps( mul, _mm256_loadu_ps( (float const*)(ptr) ) ) )
    #define stbir__simdf8_madd_mem4( out, add, mul, ptr ) (out) = _mm256_add_ps( add, _mm256_setr_m128( _mm_mul_ps( mul, _mm_loadu_ps( (float const*)(ptr) ) ), _mm_setzero_ps() ) )
    #endif
    #define stbir__if_simdf8_cast_to_simdf4( val ) _mm256_castps256_ps128( val )

    #ifdef STBIR_AVX512
      #define STBIR_SIMD16
      #define stbir__simdf16 __m512
      #define stbir__simdf16_load( out, ptr ) (out) = _mm512_loadu_ps( (float const *)(ptr) )
      #define stbir__simdf16_store( ptr, reg ) _mm512_storeu_ps( (float*)(ptr), reg )
      #define stbir__simdf16_mult( out, a, b ) (out) = _mm512_mul_ps( (a), (b) )
      #define stbir__simdf16_frep16( fval ) _mm512_set1_ps( fval )
      #define stbir__simdf16_cast_to_simdf4( val ) _mm512_castps512_ps128( val )
      #ifdef STBIR_USE_FMA
      #define stbir__simdf16_madd( out, add, mul1, mul2 ) (out) = _mm512_fmadd_ps( mul1, mul2, add )
      #else
      #define stbir__simdf16_madd( out, add, mul1, mul2 ) (out) = _mm512_add_ps( add, _mm512_mul_ps( mul1, mul2 ) )
      #endif
    #endif
  #endif

#elif defined(STBIR_NEON)
  #include <arm_neon.h>

  #define stbir__simdf float32x4_t
  #define stbir__simdi uint32x4_t

  #define stbir_simdi_castf( reg ) vreinterpretq_u32_f32(reg)
  #define stbir_simdf_casti( reg ) vreinterpretq_f32_u32(reg)

  #define stbir__simdf_load( reg, ptr )  (reg) = vld1q_f32( (float const*)(ptr) )
  #define stbir__simdf_load1z( out, ptr ) (out) = vld1q_lane_f32( (float const*)(ptr), vdupq_n_f32(0), 0 )
  #define stbir__simdf_load2( out, ptr )  (out) = vcombine_f32( vld1_f32( (float const*)(ptr) ), vcreate_f32(0) )
  #define stbir__simdf_load2z( out, ptr ) (out) = vcombine_f32( vld1_f32( (float const*)(ptr) ), vcreate_f32(0) )
  #define stbir__simdf_frep4( fvar ) vdupq_n_f32( fvar )

  #define stbir__simdf_store( ptr, reg )  vst1q_f32( (float*)(ptr), reg )
  #define stbir__simdf_store1( ptr, reg ) vst1q_lane_f32( (float*)(ptr), reg, 0 )
  #define stbir__simdf_store2( ptr, reg ) vst1_f32( (float*)(ptr), vget_low_f32(reg) )

  #define stbir__prefetch( ptr )

  #define stbir__simdf_add( out, reg0, reg1 ) (out) = vaddq_f32( reg0, reg1 )
  #define stbir__simdf_mult( out, reg0, reg1 ) (out) = vmulq_f32( reg0, reg1 )
  #define stbir__simdf_mult_mem( out, reg, ptr ) (out) = vmulq_f32( reg, vld1q_f32( (float const*)(ptr) ) )

  #ifdef STBIR_USE_FMA
  #define stbir__simdf_madd( out, add, mul1, mul2 ) (out) = vfmaq_f32( add, mul1, mul2 )
  #define stbir__simdf_madd_mem( out, add, mul, ptr ) (out) = vfmaq_f32( add, mul, vld1q_f32( (float const*)(ptr) ) )
  #else
  #define stbir__simdf_madd( out, add, mul1, mul2 ) (out) = vaddq_f32( add, vmulq_f32( mul1, mul2 ) )
  #define stbir__simdf_madd_mem( out, add, mul, ptr ) (out) = vaddq_f32( add, vmulq_f32( mul, vld1q_f32( (float const*)(ptr) ) ) )
  #endif

  #define stbir__simdf_min( out, reg0, reg1 ) (out) = vminnmq_f32( reg0, reg1 )
  #define stbir__simdf_max( out, reg0, reg1 ) (out) = vmaxnmq_f32( reg0, reg1 )

  #define stbir__simdf_0123ABCDto3ABx( out, reg0, reg1 ) (out) = vextq_f32( reg0, reg1, 3 )
  #define stbir__simdf_0123ABCDto23Ax( out, reg0, reg1 ) (out) = vextq_f32( reg0, reg1, 2 )

  #define stbir_make16(a,b,c,d) (uint8x16_t){4*a+0,4*a+1,4*a+2,4*a+3,4*b+0,4*b+1,4*b+2,4*b+3,4*c+0,4*c+1,4*c+2,4*c+3,4*d+0,4*d+1,4*d+2,4*d+3}
  #define stbir__simdf_swiz( reg, one, two, three, four ) vreinterpretq_f32_u8( vqtbl1q_u8( vreinterpretq_u8_f32(reg), stbir_make16(one, two, three, four) ) )

  #define stbir__simdi_and( out, reg0, reg1 ) (out) = vandq_u32( reg0, reg1 )
  #define stbir__simdi_or( out, reg0, reg1 )  (out) = vorrq_u32( reg0, reg1 )
  #define stbir__simdi_32shr( out, reg, imm ) (out) = vshrq_n_u32( reg, imm )

  #define stbir__simdi_16madd( out, reg0, reg1 ) \
  { \
    int16x8_t r0 = vreinterpretq_s16_u32(reg0); \
    int16x8_t r1 = vreinterpretq_s16_u32(reg1); \
    int32x4_t tmp0 = vmull_s16( vget_low_s16(r0), vget_low_s16(r1) ); \
    int32x4_t tmp1 = vmull_s16( vget_high_s16(r0), vget_high_s16(r1) ); \
    (out) = vreinterpretq_u32_s32( vpaddq_s32(tmp0, tmp1) ); \
  }

  #define stbir__pack_and_store_16_u8( ptr, r0, r1, r2, r3 ) \
  { \
    int16x4x2_t tmp0 = vzip_s16( vqmovn_s32(vreinterpretq_s32_u32(r0)), vqmovn_s32(vreinterpretq_s32_u32(r2)) ); \
    int16x4x2_t tmp1 = vzip_s16( vqmovn_s32(vreinterpretq_s32_u32(r1)), vqmovn_s32(vreinterpretq_s32_u32(r3)) ); \
    uint8x8x2_t out = \
    { { \
      vqmovun_s16( vcombine_s16(tmp0.val[0], tmp0.val[1]) ), \
      vqmovun_s16( vcombine_s16(tmp1.val[0], tmp1.val[1]) ), \
    } }; \
    vst2_u8(ptr, out); \
  }

  #define stbir__simdf_load4_encode( o0, o1, o2, o3, ptr ) \
  { \
    float32x4x4_t tmp = vld4q_f32(ptr); \
    o0 = tmp.val[0]; \
    o1 = tmp.val[1]; \
    o2 = tmp.val[2]; \
    o3 = tmp.val[3]; \
  }

  #define STBIR__SIMDI_CONST(var, x) stbir__simdi var = { x, x, x, x }
  #define STBIR__CONSTI(var) (var)

  #define STBIR_SIMD
#endif // SSE2 / NEON

#endif // STBIR_NO_SIMD

#if defined(STBIR_SIMD16)
  #define stbir__simdfX stbir__simdf16
  #define stbir__simdfX_load stbir__simdf16_load
  #define stbir__simdfX_mult stbir__simdf16_mult
  #define stbir__simdfX_store stbir__simdf16_store
  #define stbir__simdf_frepX stbir__simdf16_frep16
  #define stbir__simdfX_madd stbir__simdf16_madd
  #define stbir__simdfX_float_count 16
  #define stbir__simdfX_cast_to_simdf4( val ) stbir__simdf16_cast_to_simdf4( val )
#elif defined(STBIR_SIMD8)
  #define stbir__simdfX stbir__simdf8
  #define stbir__simdfX_load stbir__simdf8_load
  #define stbir__simdfX_mult stbir__simdf8_mult
  #define stbir__simdfX_store stbir__simdf8_store
  #define stbir__simdf_frepX stbir__simdf8_frep8
  #define stbir__simdfX_madd stbir__simdf8_madd
  #define stbir__simdfX_float_count 8
  #define stbir__simdfX_cast_to_simdf4( val ) stbir__if_simdf8_cast_to_simdf4( val )
#elif defined(STBIR_SIMD)
  #define stbir__simdfX stbir__simdf
  #define stbir__simdfX_load stbir__simdf_load
  #define stbir__simdfX_mult stbir__simdf_mult
  #define stbir__simdfX_store stbir__simdf_store
  #define stbir__simdf_frepX stbir__simdf_frep4
  #define stbir__simdfX_madd stbir__simdf_madd
  #define stbir__simdfX_float_count 4
  #define stbir__simdfX_cast_to_simdf4( val ) ( val )
#endif

#ifdef STBIR_SIMD

#define stbir__simdf_0123to2222( out, reg ) (out) = stbir__simdf_swiz( reg, 2,2,2,2 )
#define stbir__simdf_0123to1111( out, reg ) (out) = stbir__simdf_swiz( reg, 1,1,1,1 )
#define stbir__simdf_0123to0000( out, reg ) (out) = stbir__simdf_swiz( reg, 0,0,0,0 )
#define stbir__simdf_0123to0001( out, reg ) (out) = stbir__simdf_swiz( reg, 0,0,0,1 )
#define stbir__simdf_0123to1122( out, reg ) (out) = stbir__simdf_swiz( reg, 1,1,2,2 )
#define stbir__simdf_0123to2333( out, reg ) (out) = stbir__simdf_swiz( reg, 2,3,3,3 )
#define stbir__simdf_0123to1230( out, reg ) (out) = stbir__simdf_swiz( reg, 1,2,3,0 )
#define stbir__simdf_0123to2301( out, reg ) (out) = stbir__simdf_swiz( reg, 2,3,0,1 )

typedef union stbir__simdi_u32
{
  stbir_uint32 m128i_u32[4];
  int m128i_i32[4];
  stbir__simdi m128i_i128;
} stbir__simdi_u32;

static const STBIR__SIMDI_CONST(STBIR_almost_zero,   (127 - 13) << 23);
static const STBIR__SIMDI_CONST(STBIR_almost_one,    0x3f7fffff);
static const STBIR__SIMDI_CONST(STBIR_mantissa_mask, 0xff);
static const STBIR__SIMDI_CONST(STBIR_topscale,      0x02000000);

#define STBIR_SIMD_STREAMOUT_PTR( star ) STBIR_STREAMOUT_PTR( star )
#define STBIR_SIMD_NO_UNROLL(ptr) STBIR_NO_UNROLL(ptr)
#define STBIR_SIMD_NO_UNROLL_LOOP_START STBIR_NO_UNROLL_LOOP_START
#define STBIR_SIMD_NO_UNROLL_LOOP_START_INF_FOR STBIR_NO_UNROLL_LOOP_START_INF_FOR

static void stbir_simd_memcpy( void * dest, void const * src, size_t bytes )
{
  char STBIR_SIMD_STREAMOUT_PTR(*) d = (char*) dest;
  char STBIR_SIMD_STREAMOUT_PTR(*) d_end = ((char*) dest) + bytes;
  char const * s = (char const*) src;

  STBIR_ASSERT( ( ( d >= ( (char const*)src) + bytes ) ) || ( ( d + bytes ) <= (char const*)src ) );

  if ( bytes < (16*stbir__simdfX_float_count) )
  {
    if ( bytes < 16 )
    {
      if ( bytes )
      {
        STBIR_SIMD_NO_UNROLL_LOOP_START
        do
        {
          STBIR_SIMD_NO_UNROLL(d);
          d[0] = s[0];
          ++d;
          ++s;
        } while ( d < d_end );
      }
    }
    else
    {
      stbir__simdf x;
      stbir__simdf_load( x, s );
      stbir__simdf_store( d, x );
      s += ( ( ( (size_t)d ) + 16 ) & ~(size_t)15 ) - (size_t)d;
      d = (char*)( ( ( (size_t)d ) + 16 ) & ~(size_t)15 );

      STBIR_SIMD_NO_UNROLL_LOOP_START_INF_FOR
      for(;;)
      {
        STBIR_SIMD_NO_UNROLL(d);
        if ( d > ( d_end - 16 ) )
        {
          if ( d == d_end )
            return;
          s -= d - ( d_end - 16 );
          d = d_end - 16;
        }
        stbir__simdf_load( x, s );
        stbir__simdf_store( d, x );
        d += 16;
        s += 16;
      }
    }
  }
  else
  {
    stbir__simdfX x0, x1, x2, x3;
    stbir__simdfX_load( x0, s +  0*stbir__simdfX_float_count );
    stbir__simdfX_load( x1, s +  4*stbir__simdfX_float_count );
    stbir__simdfX_load( x2, s +  8*stbir__simdfX_float_count );
    stbir__simdfX_load( x3, s + 12*stbir__simdfX_float_count );
    stbir__simdfX_store( d +  0*stbir__simdfX_float_count, x0 );
    stbir__simdfX_store( d +  4*stbir__simdfX_float_count, x1 );
    stbir__simdfX_store( d +  8*stbir__simdfX_float_count, x2 );
    stbir__simdfX_store( d + 12*stbir__simdfX_float_count, x3 );
    s += ( ( ( (size_t)d ) + (16*stbir__simdfX_float_count) ) & ~((size_t)(16*stbir__simdfX_float_count)-1) ) - (size_t)d;
    d = (char*)( ( ( (size_t)d ) + (16*stbir__simdfX_float_count) ) & ~((size_t)(16*stbir__simdfX_float_count)-1) );

    STBIR_SIMD_NO_UNROLL_LOOP_START_INF_FOR
    for(;;)
    {
      STBIR_SIMD_NO_UNROLL(d);
      if ( d > ( d_end - (16*stbir__simdfX_float_count) ) )
      {
        if ( d == d_end )
          return;
        s -= d - ( d_end - (16*stbir__simdfX_float_count) );
        d = d_end - (16*stbir__simdfX_float_count);
      }
      stbir__simdfX_load( x0, s +  0*stbir__simdfX_float_count );
      stbir__simdfX_load( x1, s +  4*stbir__simdfX_float_count );
      stbir__simdfX_load( x2, s +  8*stbir__simdfX_float_count );
      stbir__simdfX_load( x3, s + 12*stbir__simdfX_float_count );
      stbir__simdfX_store( d +  0*stbir__simdfX_float_count, x0 );
      stbir__simdfX_store( d +  4*stbir__simdfX_float_count, x1 );
      stbir__simdfX_store( d +  8*stbir__simdfX_float_count, x2 );
      stbir__simdfX_store( d + 12*stbir__simdfX_float_count, x3 );
      d += (16*stbir__simdfX_float_count);
      s += (16*stbir__simdfX_float_count);
    }
  }
}

#define STBIR_MEMCPY stbir_simd_memcpy

static void stbir_overlapping_memcpy( float * dest, float const * src, size_t count )
{
  float STBIR_SIMD_STREAMOUT_PTR(*) sd = (float*) src;
  float STBIR_SIMD_STREAMOUT_PTR(*) s_end = ((float*) src) + count;
  ptrdiff_t ofs_to_dest = dest - src;

  if ( ofs_to_dest >= 4 )
  {
    float STBIR_SIMD_STREAMOUT_PTR(*) s_end4 = ((float*) src) + (count & ~(size_t)3);
    STBIR_SIMD_NO_UNROLL_LOOP_START
    do
    {
      stbir__simdf x;
      STBIR_SIMD_NO_UNROLL(sd);
      stbir__simdf_load( x, sd );
      stbir__simdf_store( ( sd + ofs_to_dest ), x );
      sd += 4;
    } while ( sd < s_end4 );

    if ( sd == s_end )
      return;
  }

  do
  {
    STBIR_SIMD_NO_UNROLL(sd);
    sd[ ofs_to_dest ] = sd[ 0 ];
    ++sd;
  } while ( sd < s_end );
}

#else // scalar

#define STBIR_SIMD_STREAMOUT_PTR( star ) STBIR_STREAMOUT_PTR( star )
#define STBIR_SIMD_NO_UNROLL(ptr)
#define STBIR_SIMD_NO_UNROLL_LOOP_START
#define STBIR_SIMD_NO_UNROLL_LOOP_START_INF_FOR
#define STBIR_MEMCPY( dest, src, len ) memcpy( dest, src, len )

static void stbir_overlapping_memcpy( float * dest, float const * src, size_t count )
{
  float STBIR_SIMD_STREAMOUT_PTR(*) sd = (float*) src;
  float STBIR_SIMD_STREAMOUT_PTR(*) s_end = ((float*) src) + count;
  ptrdiff_t ofs_to_dest = dest - src;

  if ( ofs_to_dest >= 2 )
  {
    float STBIR_SIMD_STREAMOUT_PTR(*) s_end2 = ((float*) src) + (count & ~(size_t)1);
    STBIR_NO_UNROLL_LOOP_START
    do
    {
      float a, b;
      STBIR_NO_UNROLL(sd);
      a = sd[0];
      b = sd[1];
      sd[ ofs_to_dest ] = a;
      sd[ ofs_to_dest + 1 ] = b;
      sd += 2;
    } while ( sd < s_end2 );

    if ( sd == s_end )
      return;
  }

  STBIR_NO_UNROLL_LOOP_START
  do
  {
    STBIR_NO_UNROLL(sd);
    sd[ ofs_to_dest ] = sd[ 0 ];
    ++sd;
  } while ( sd < s_end );
}

#endif // STBIR_SIMD

// =========================================================================
// Mitchell filter & exact-scale downsample coefficient construction (CLAMP)
// =========================================================================

static stbir__inline stbir_real stbir__filter_mitchell(stbir_real x)
{
  stbir_real const B = (stbir_real) 1.0 / (stbir_real) 3.0;
  if ( x < (stbir_real) 0.0 ) x = -x;

  if (x < (stbir_real) 1.0)
    return (((stbir_real) 6.0 - (stbir_real) 2.0*B) + x*x*(((stbir_real) 9.0 - (stbir_real) 6.0*B)*x - ((stbir_real) 15.0 - (stbir_real) 9.0*B)))/(stbir_real) 6.0;
  else if (x < (stbir_real) 2.0)
    return (((stbir_real) 12.0 - (stbir_real) 4.0*B) + x*(((stbir_real) 12.0*B - (stbir_real) 24.0) + x*(((stbir_real) 15.0 - (stbir_real) 9.0*B) + ((stbir_real) 2.0*B - (stbir_real) 3.0)*x)))/(stbir_real) 6.0;

  return (stbir_real) 0.0;
}

static stbir_real stbir__too_small_coefficient_sum_for( stbir__scale_info const * scale_info )
{
  return stbir__too_small_coefficient_sum * scale_info->scale;
}

static int stbir__floor_to_int( stbir_real x )
{
  int i = (int) x;
  return ( (stbir_real)i > x ) ? i - 1 : i;
}

static int stbir__ceil_to_int( stbir_real x )
{
  int i = (int) x;
  return ( (stbir_real)i < x ) ? i + 1 : i;
}

static stbir_real stbir__filter_radius_in_input_pixels( stbir__scale_info const * scale_info )
{
  return (stbir_real) 2.0 * scale_info->inv_scale;
}

static int stbir__get_filter_pixel_width( stbir__scale_info const * scale_info )
{
  return stbir__ceil_to_int( (stbir_real)2.0 * stbir__filter_radius_in_input_pixels( scale_info ) );
}

static int stbir__get_coefficient_width( stbir__sampler const * samp )
{
  return stbir__ceil_to_int( (stbir_real)2.0 * stbir__filter_radius_in_input_pixels( &samp->scale_info ) ) + 1;
}

static stbir__inline int stbir__edge_clamp( int n, int max )
{
  if ( n < 0 ) return 0;
  if ( n >= max ) return max - 1;
  return n;
}

static void stbir__clip_in_pixel_range( int first, int last, int * first_pixel, int * last_pixel )
{
  if ( last < first )
    last = first;
  *first_pixel = first;
  *last_pixel = last;
}

static void stbir__clip_out_pixel_range( int first, int last, int out_size, int * first_pixel, int * last_pixel )
{
  if ( first < 0 )
    first = 0;
  if ( last >= out_size )
    last = out_size - 1;
  *first_pixel = first;
  *last_pixel = last;
}

#define stbir__tie_epsilon ( ( sizeof( stbir_real ) == 4 ) ? (stbir_real)( 1.0 / ( 1 << 18 ) ) : (stbir_real)( 1.0 / ( (stbir_int64)1 << 36 ) ) )

static void stbir__calculate_in_pixel_range( int * first_pixel, int * last_pixel, stbir_real out_pixel_center, stbir_real out_filter_radius, stbir_real inv_scale )
{
  stbir_real in_pixel_influence_lowerbound = ( out_pixel_center - out_filter_radius ) * inv_scale;
  stbir_real in_pixel_influence_upperbound = ( out_pixel_center + out_filter_radius ) * inv_scale;
  stbir__clip_in_pixel_range(
    stbir__floor_to_int( in_pixel_influence_lowerbound + (stbir_real)0.5 + stbir__tie_epsilon ),
    stbir__floor_to_int( in_pixel_influence_upperbound - (stbir_real)0.5 + stbir__tie_epsilon ),
    first_pixel, last_pixel );
}

static stbir_real stbir__tap_offset( stbir__scale_info const * scale_info, int o, int i )
{
  stbir_int64 numer = ( 2 * (stbir_int64)o + 1 ) * (stbir_int64)scale_info->scale_denominator
                    - ( 2 * (stbir_int64)i + 1 ) * (stbir_int64)scale_info->scale_numerator;
  return (stbir_real)numer * scale_info->tap_scale_out;
}

static void stbir__exact_output_range( stbir_int64 numer, stbir_int64 den, stbir_real den_reciprocal, stbir_real support, int * first, int * last )
{
  int q = (int)( numer / den );
  stbir_real f = (stbir_real)( numer % den ) * den_reciprocal;
  *first = q + stbir__floor_to_int( f - support - (stbir_real)0.5 - stbir__tie_epsilon ) + 1;
  *last  = q + stbir__floor_to_int( f + support - (stbir_real)0.5 - stbir__tie_epsilon );
}

static void stbir__insert_coeff( stbir__contributors * contribs, float * coeffs, int new_pixel, float new_coeff, int max_width )
{
  if ( contribs->n1 < contribs->n0 )
  {
    contribs->n0 = contribs->n1 = new_pixel;
    coeffs[0] = new_coeff;
  }
  else if ( new_pixel <= contribs->n1 )
  {
    if ( new_pixel < contribs->n0 )
    {
      if ( ( contribs->n1 - new_pixel + 1 ) <= max_width )
      {
        int j, o = contribs->n0 - new_pixel;
        for ( j = contribs->n1 - contribs->n0 ; j >= 0 ; j-- )
          coeffs[ j + o ] = coeffs[ j ];
        for ( j = 1 ; j < o ; j++ )
          coeffs[ j ] = 0;
        coeffs[ 0 ] = new_coeff;
        contribs->n0 = new_pixel;
      }
    }
    else
    {
      coeffs[ new_pixel - contribs->n0 ] += new_coeff;
    }
  }
  else
  {
    if ( ( new_pixel - contribs->n0 + 1 ) <= max_width )
    {
      int j, e = new_pixel - contribs->n0;
      for ( j = ( contribs->n1 - contribs->n0 ) + 1 ; j < e ; j++ )
        coeffs[j] = 0;
      coeffs[ e ] = new_coeff;
      contribs->n1 = new_pixel;
    }
  }
}

static void stbir__input_out_pixel_range( stbir__scale_info const * scale_info, int i, stbir_real support, int * first_pixel, int * last_pixel )
{
  stbir_int64 numer = ( 2 * (stbir_int64)i + 1 ) * (stbir_int64)scale_info->scale_numerator;
  int first, last;
  stbir__exact_output_range( numer, 2 * (stbir_int64)scale_info->scale_denominator, scale_info->tap_scale_out, support, &first, &last );
  stbir__clip_out_pixel_range( first, last, scale_info->output_sub_size, first_pixel, last_pixel );
}

static void stbir__calculate_coefficients_for_gather_downsample( int start, int end, stbir_real support, stbir__scale_info const * scale_info, int coefficient_width, stbir__contributors * contributors, float * coefficient_group )
{
  int in_pixel, i;
  int first_out_inited = -1;
  int out_size = scale_info->output_sub_size;
  int numerator = (int)scale_info->scale_numerator;
  int polyphase = ( numerator < out_size );

  for (in_pixel = start; in_pixel < end; in_pixel++)
  {
    int out_first_pixel, out_last_pixel;
    stbir__input_out_pixel_range( scale_info, in_pixel, support, &out_first_pixel, &out_last_pixel );

    if ( out_first_pixel > out_last_pixel )
      continue;

    if ( polyphase )
    {
      if ( out_first_pixel >= numerator )
        break;
      if ( out_last_pixel >= numerator )
        out_last_pixel = numerator - 1;
    }

    for (i = 0; i <= out_last_pixel - out_first_pixel; i++)
    {
      stbir_real weight = stbir__filter_mitchell( stbir__tap_offset( scale_info, i + out_first_pixel, in_pixel ) );
      float coeff = 0.0f;

      if ( ( weight >= stbir__too_small_coefficient ) || ( weight <= -stbir__too_small_coefficient ) )
        coeff = (float) ( weight * scale_info->scale );

      {
        int out = i + out_first_pixel;
        float * coeffs = coefficient_group + (size_t)out * coefficient_width;
        stbir__contributors * contribs = contributors + out;

        if ( out > first_out_inited )
        {
          STBIR_ASSERT( out == ( first_out_inited + 1 ) );
          first_out_inited = out;
          contribs->n0 = in_pixel;
          contribs->n1 = in_pixel;
          coeffs[0] = coeff;
        }
        else
        {
          if ( coeffs[0] == 0.0f )
          {
            STBIR_ASSERT( ( in_pixel - contribs->n0 ) == 1 );
            contribs->n0 = in_pixel;
          }
          contribs->n1 = in_pixel;
          STBIR_ASSERT( ( in_pixel - contribs->n0 ) < coefficient_width );
          coeffs[in_pixel - contribs->n0] = coeff;
        }
      }
    }
  }
}

static stbir__inline void stbir__fold_and_trim_contributor( stbir__contributors * contributor, float * coefficient_group, int coefficient_width, int input_size, stbir__filter_extent_info * extents )
{
  int input_last_pixel = input_size - 1;
  int i;

  // STBIR_EDGE_CLAMP: right edge first, then left edge, preserving exact summation order.
  if ( contributor->n1 > input_last_pixel )
  {
    int first = contributor->n0;
    int last = contributor->n1;
    contributor->n1 = input_last_pixel;
    for (i = input_size; i <= last; i++)
      stbir__insert_coeff( contributor, coefficient_group, input_last_pixel, coefficient_group[i - first], coefficient_width );
  }

  if ( contributor->n0 < 0 )
  {
    int first = contributor->n0;
    float * coeff = coefficient_group - ( first + 1 );
    float first_coeff;

    for (i = -1; i > first; i--)
      stbir__insert_coeff( contributor, coefficient_group, 0, *coeff--, coefficient_width );

    first_coeff = coeff[0];

    contributor->n0 = 0;
    for (i = 0; i <= contributor->n1; i++)
      coefficient_group[i] = coefficient_group[i - first];

    stbir__insert_coeff( contributor, coefficient_group, 0, first_coeff, coefficient_width );
  }

  if ( contributor->n0 <= contributor->n1 )
  {
    int count = contributor->n1 - contributor->n0 + 1;
    while ( count && ( coefficient_group[count - 1] == 0.0f ) )
      --count;

    contributor->n1 = contributor->n0 + count - 1;

    if ( count > 0 )
    {
      if ( contributor->n0 < extents->lowest )
        extents->lowest = contributor->n0;
      if ( contributor->n1 > extents->highest )
        extents->highest = contributor->n1;
      if ( count > extents->widest )
        extents->widest = count;
    }

    for (i = count; i < coefficient_width; i++)
      coefficient_group[i] = 0.0f;
  }
}

static void stbir__cleanup_gathered_coefficients( stbir__filter_extent_info * filter_info, stbir__scale_info const * scale_info, int num_contributors, stbir__contributors * contributors, float * coefficients, int coefficient_width )
{
  int input_size = scale_info->input_full_size;
  int numerator = (int)scale_info->scale_numerator;
  int denominator = (int)scale_info->scale_denominator;
  int polyphase = ( numerator < num_contributors );
  int calculated = polyphase ? numerator : num_contributors;
  stbir_real too_small_sum = stbir__too_small_coefficient_sum_for( scale_info );
  int n, i;

  for (n = 0; n < calculated; n++)
  {
    stbir__contributors * contributor = contributors + n;
    float * coefficient_group = coefficients + (size_t)n * coefficient_width;
    stbir_real total_filter = 0;
    int last = contributor->n1 - contributor->n0;

    for (i = 0; i <= last; i++)
    {
      total_filter += (stbir_real) coefficient_group[i];
      STBIR_ASSERT( ( coefficient_group[i] >= -2.0f ) && ( coefficient_group[i] <= 2.0f ) );
    }

    if ( ( total_filter < too_small_sum ) && ( total_filter > -too_small_sum ) )
    {
      contributor->n1 = contributor->n0;
      coefficient_group[0] = 0.0f;
    }
    else if ( ( total_filter < ( (stbir_real)1.0 - stbir__renorm_tolerance ) ) || ( total_filter > ( (stbir_real)1.0 + stbir__renorm_tolerance ) ) )
    {
      stbir_real filter_scale = (stbir_real)1.0 / total_filter;
      for (i = 0; i <= last; i++)
        coefficient_group[i] = (float) ( coefficient_group[i] * filter_scale );
    }
  }

  if ( polyphase )
  {
    for (n = numerator; n < num_contributors; n++)
    {
      contributors[n].n0 = contributors[n - numerator].n0 + denominator;
      contributors[n].n1 = contributors[n - numerator].n1 + denominator;
    }
    stbir_overlapping_memcpy( coefficients + (size_t)numerator * coefficient_width, coefficients, (size_t)( num_contributors - numerator ) * coefficient_width );
  }

  filter_info->lowest = 0x7fffffff;
  filter_info->highest = -0x7fffffff;
  filter_info->widest = -1;
  for (n = 0; n < num_contributors; n++)
    stbir__fold_and_trim_contributor( contributors + n, coefficients + (size_t)n * coefficient_width, coefficient_width, input_size, filter_info );
}

static int stbir__horizontal_read_extent( stbir__contributors const * contribs, int widest )
{
  int mod, extent;
  if ( widest <= 17 )
    return widest;
  mod = widest & 3;
  extent = ( ( ( contribs->n1 - contribs->n0 + 1 ) - mod + 3 ) & ~3 ) + mod;
  if ( extent < ( 8 + mod ) )
    extent = 8 + mod;
  return extent;
}

#define STBIR__COEFFICIENT_PAD( widest ) ( ( (widest) & 3 ) == 3 )
#define STBIR__COLUMN_ENTRY_FLOATS( widest ) ( 2 + (widest) + STBIR__COEFFICIENT_PAD( widest ) )

static void stbir__pack_column_entries( int num_entries, float * coefficients, int coefficient_width, int widest )
{
  int entry_floats = STBIR__COLUMN_ENTRY_FLOATS( widest );
  int i, j;

  for (i = 0; i < num_entries; i++)
  {
    int n = ( entry_floats > coefficient_width ) ? ( num_entries - 1 - i ) : i;
    float * coefficient_group = coefficients + (size_t)n * coefficient_width;
    float * entry_coefficients = coefficients + (size_t)n * entry_floats + 2;

    if ( entry_coefficients > coefficient_group )
    {
      for (j = widest - 1; j >= 0; j--)
        entry_coefficients[j] = coefficient_group[j];
    }
    else
    {
      for (j = 0; j < widest; j++)
        entry_coefficients[j] = coefficient_group[j];
    }

    if ( STBIR__COEFFICIENT_PAD( widest ) )
      entry_coefficients[widest] = 0.0f;
  }
}

static void stbir__clip_contributor_reads( int num_contributors, stbir__contributors * contributors, float * coefficients, int stride, int widest, int row0, int row1 )
{
  int row_end = row1 + 1;
  stbir__contributors * contribs = contributors + num_contributors - 1;
  float * coeffs = coefficients + (size_t)stride * ( num_contributors - 1 );
  STBIR__UNUSED( row0 );

  while ( ( contribs >= contributors ) && ( ( contribs->n0 + widest * 2 ) >= row_end ) )
  {
    if ( ( contribs->n0 + widest ) > row_end )
    {
      int stop_range = stbir__horizontal_read_extent( contribs, widest );
      if ( ( contribs->n0 + stop_range ) > row_end )
      {
        int new_n0 = row_end - stop_range;
        int num = contribs->n1 - contribs->n0 + 1;
        int backup = contribs->n0 - new_n0;
        float * from_co = coeffs + num - 1;
        float * to_co = from_co + backup;

        STBIR_ASSERT( ( new_n0 >= row0 ) && ( new_n0 < contribs->n0 ) );

        while ( num )
        {
          *to_co-- = *from_co--;
          --num;
        }
        while ( to_co >= coeffs )
          *to_co-- = 0;
        contribs->n0 = new_n0;
        STBIR_ASSERT( ( contribs->n0 + stbir__horizontal_read_extent( contribs, widest ) ) <= row_end );
      }
    }
    --contribs;
    coeffs -= stride;
  }
}

static int stbir__pack_coefficients( int num_contributors, stbir__contributors * contributors, float * coefficients, int coefficient_width, int widest, int row0, int row1 )
{
  stbir__pack_column_entries( num_contributors, coefficients, coefficient_width, widest );
  stbir__clip_contributor_reads( num_contributors, contributors, coefficients + 2, STBIR__COLUMN_ENTRY_FLOATS( widest ), widest, row0, row1 );
  return widest;
}

static void stbir__polyphase_edge_bounds( stbir__sampler const * samp, int * out_prologue, int * out_epilogue )
{
  stbir__scale_info const * scale_info = &samp->scale_info;
  int num_contributors = samp->num_contributors;
  stbir_real in_pixels_radius = stbir__filter_radius_in_input_pixels( scale_info );
  int prologue = 0;
  int epilogue = 0;
  int n;

  for (n = 0; n < num_contributors; n++)
  {
    stbir_real in_first_pixel = ( (stbir_real)n + (stbir_real)0.5 ) * scale_info->inv_scale - in_pixels_radius;
    if ( stbir__floor_to_int( in_first_pixel + (stbir_real)0.5 ) >= 0 )
      break;
    ++prologue;
  }

  for (n = num_contributors - 1; n >= 0; n--)
  {
    stbir_real in_last_pixel = ( (stbir_real)n + (stbir_real)0.5 ) * scale_info->inv_scale + in_pixels_radius;
    if ( stbir__floor_to_int( in_last_pixel - (stbir_real)0.5 ) < scale_info->input_full_size )
      break;
    ++epilogue;
  }

  *out_prologue = prologue + 1;
  *out_epilogue = epilogue + 1;
}

#define STBIR__POLYPHASE_MIN_BLOCK 256

static void stbir__plan_polyphase_sharing( stbir__sampler * samp, int reads_get_clipped )
{
  int num_contributors = samp->num_contributors;
  int numerator = (int) samp->scale_info.scale_numerator;
  int prologue, epilogue, period, repeating;

  samp->shared_period = 0;
  samp->shared_prologue = 0;
  samp->shared_epilogue = 0;
  samp->shared_block_n0 = 0;
  samp->shared_block_shift = 0;
  samp->shared_epilogue_n0 = 0;

  if ( numerator >= num_contributors )
    return;

  stbir__polyphase_edge_bounds( samp, &prologue, &epilogue );
  prologue = ( ( prologue + numerator - 1 ) / numerator ) * numerator;

  if ( reads_get_clipped )
    epilogue += (int)( (stbir_real)2.0 * (stbir_real)samp->coefficient_width * samp->scale_info.scale ) + 2;

  period = numerator;
  if ( ( numerator > 1 ) && ( reads_get_clipped ) )
  {
    while ( period < STBIR__POLYPHASE_MIN_BLOCK )
      period += numerator;
  }

  repeating = num_contributors - prologue - epilogue;
  if ( repeating < period )
    return;

  samp->shared_period = period;
  samp->shared_prologue = prologue;
  samp->shared_epilogue = epilogue;
  samp->coefficients_size = (size_t)( prologue + period + epilogue ) * STBIR__COLUMN_ENTRY_FLOATS( samp->coefficient_width ) * sizeof(float) + sizeof(float)*STBIR_INPUT_CALLBACK_PADDING;
  samp->contributors_size = (size_t)( prologue + period + epilogue + 1 ) * sizeof(stbir__contributors);
}

static void stbir__shared_output_range( stbir__sampler const * samp, int x, int * n0, int * n1 )
{
  int prologue = samp->shared_prologue;
  int period = samp->shared_period;
  int epilogue = samp->shared_epilogue;
  int num_contributors = samp->num_contributors;
  stbir__contributors const * contributor;
  int shift = 0;

  if ( x >= num_contributors - epilogue )
    contributor = samp->contributors + prologue + period + ( x - ( num_contributors - epilogue ) );
  else if ( x >= prologue )
  {
    contributor = samp->contributors + prologue + ( ( x - prologue ) % period );
    shift = ( ( x - prologue ) / period ) * ( period / (int) samp->scale_info.scale_numerator ) * (int) samp->scale_info.scale_denominator;
  }
  else
    contributor = samp->contributors + x;

  *n0 = contributor->n0 + shift;
  *n1 = contributor->n1 + shift;
}

static void stbir__output_range( stbir__sampler const * samp, int x, int * n0, int * n1 )
{
  if ( samp->shared_period )
    stbir__shared_output_range( samp, x, n0, n1 );
  else
  {
    *n0 = samp->contributors[ x ].n0;
    *n1 = samp->contributors[ x ].n1;
  }
}

static void stbir__cleanup_shared_coefficients( stbir__sampler * samp )
{
  stbir__scale_info const * scale_info = &samp->scale_info;
  int input_size = scale_info->input_full_size;
  int num_contributors = samp->num_contributors;
  int coefficient_width = samp->coefficient_width;
  int numerator = (int) scale_info->scale_numerator;
  int denominator = (int) scale_info->scale_denominator;
  int prologue = samp->shared_prologue;
  int period = samp->shared_period;
  int epilogue = samp->shared_epilogue;
  stbir__contributors * contributors = samp->contributors;
  float * coefficients = samp->coefficients;
  float * phase_coefficients = coefficients + (size_t)prologue * coefficient_width;
  stbir__filter_extent_info * extents = &samp->extent_info;
  stbir_real too_small_sum = stbir__too_small_coefficient_sum_for( scale_info );
  int n, i;

  for (n = 0; n < numerator; n++)
  {
    stbir__contributors * contributor = contributors + n;
    float * coefficient_group = phase_coefficients + (size_t)n * coefficient_width;
    stbir_real total_filter = 0;
    int last = contributor->n1 - contributor->n0;

    for (i = 0; i <= last; i++)
    {
      total_filter += (stbir_real) coefficient_group[i];
      STBIR_ASSERT( ( coefficient_group[i] >= -2.0f ) && ( coefficient_group[i] <= 2.0f ) );
    }

    if ( ( total_filter < too_small_sum ) && ( total_filter > -too_small_sum ) )
    {
      contributor->n1 = contributor->n0;
      coefficient_group[0] = 0.0f;
    }
    else if ( ( total_filter < ( (stbir_real)1.0 - stbir__renorm_tolerance ) ) || ( total_filter > ( (stbir_real)1.0 + stbir__renorm_tolerance ) ) )
    {
      stbir_real filter_scale = (stbir_real)1.0 / total_filter;
      for (i = 0; i <= last; i++)
        coefficient_group[i] = (float) ( coefficient_group[i] * filter_scale );
    }
  }

  for (n = numerator; n < prologue + period; n++)
  {
    contributors[n].n0 = contributors[n - numerator].n0 + denominator;
    contributors[n].n1 = contributors[n - numerator].n1 + denominator;
  }
  for (n = 0; n < epilogue; n++)
  {
    int out_pixel = num_contributors - epilogue + n;
    contributors[prologue + period + n].n0 = contributors[out_pixel % numerator].n0 + ( out_pixel / numerator ) * denominator;
    contributors[prologue + period + n].n1 = contributors[out_pixel % numerator].n1 + ( out_pixel / numerator ) * denominator;
  }

  for (n = numerator; n < period; n++)
    STBIR_MEMCPY( phase_coefficients + (size_t)n * coefficient_width, phase_coefficients + (size_t)( n % numerator ) * coefficient_width, (size_t)coefficient_width * sizeof(float) );
  for (n = 0; n < prologue; n++)
    STBIR_MEMCPY( coefficients + (size_t)n * coefficient_width, phase_coefficients + (size_t)( n % numerator ) * coefficient_width, (size_t)coefficient_width * sizeof(float) );
  for (n = 0; n < epilogue; n++)
    STBIR_MEMCPY( coefficients + (size_t)( prologue + period + n ) * coefficient_width, phase_coefficients + (size_t)( ( num_contributors - epilogue + n ) % numerator ) * coefficient_width, (size_t)coefficient_width * sizeof(float) );

  extents->lowest = 0x7fffffff;
  extents->highest = -0x7fffffff;
  extents->widest = -1;
  for (n = 0; n < prologue + period + epilogue; n++)
  {
    STBIR_ASSERT( ( n < prologue ) || ( n >= prologue + period ) || ( ( contributors[n].n0 >= 0 ) && ( contributors[n].n1 < input_size ) ) );
    stbir__fold_and_trim_contributor( contributors + n, coefficients + (size_t)n * coefficient_width, coefficient_width, input_size, extents );
  }

  {
    int n0, n1;
    stbir__shared_output_range( samp, num_contributors - epilogue - 1, &n0, &n1 );
    if ( n1 > extents->highest )
      extents->highest = n1;
  }
}

static int stbir__pack_shared_coefficients( stbir__sampler * samp, int row0, int row1 )
{
  int num_contributors = samp->num_contributors;
  int widest = samp->extent_info.widest;
  int entry_floats = STBIR__COLUMN_ENTRY_FLOATS( widest );
  int prologue = samp->shared_prologue;
  int period = samp->shared_period;
  int epilogue = samp->shared_epilogue;
  int n0, n1;

  stbir__pack_column_entries( prologue + period + epilogue, samp->coefficients, samp->coefficient_width, widest );
  stbir__clip_contributor_reads( epilogue, samp->contributors + prologue + period, samp->coefficients + (size_t)( prologue + period ) * entry_floats + 2, entry_floats, widest, row0, row1 );

  stbir__shared_output_range( samp, num_contributors - epilogue - 1, &n0, &n1 );
  STBIR_ASSERT( ( n0 + widest * 2 ) < row1 + 1 );
  return widest;
}

static stbir__column_entry * stbir__column_entry_at( stbir__sampler const * samp, int index )
{
  return (stbir__column_entry *)( samp->coefficients + (size_t)index * samp->entry_floats );
}

static int stbir__fill_column_entries( stbir__sampler * samp )
{
  stbir__contributors const * contributors = samp->contributors;
  int num_entries = samp->shared_period ? ( samp->shared_prologue + samp->shared_period + samp->shared_epilogue ) : samp->num_contributors;
  int i;

  if ( samp->shared_period )
  {
    int prologue = samp->shared_prologue;
    int period = samp->shared_period;
    samp->shared_block_n0 = contributors[prologue].n0;
    samp->shared_block_shift = ( period / (int) samp->scale_info.scale_numerator ) * (int) samp->scale_info.scale_denominator;
    samp->shared_epilogue_n0 = contributors[prologue + period].n0;
  }

  for (i = 0; i < num_entries; i++)
  {
    stbir__column_entry * entry = stbir__column_entry_at( samp, i );
    int advance;

    if ( ( samp->shared_period ) && ( i == samp->shared_prologue + samp->shared_period - 1 ) )
      advance = ( samp->shared_block_n0 + samp->shared_block_shift ) - contributors[i].n0;
    else
      advance = ( i + 1 < num_entries ) ? ( contributors[i + 1].n0 - contributors[i].n0 ) : 0;

    if ( ( (stbir_int64)advance * STBIR__CHANNELS <= -0x7fffffff ) || ( (stbir_int64)advance * STBIR__CHANNELS >= 0x7fffffff ) )
      return 0;

    entry->advance = advance * STBIR__CHANNELS;
    entry->width = contributors[i].n1 - contributors[i].n0 + 1;
  }
  return 1;
}

static int stbir__output_entry_index( stbir__sampler const * samp, int x )
{
  if ( samp->shared_period )
  {
    int prologue = samp->shared_prologue;
    int period = samp->shared_period;
    int epilogue = samp->shared_epilogue;
    int num_contributors = samp->num_contributors;

    if ( x >= num_contributors - epilogue )
      return prologue + period + ( x - ( num_contributors - epilogue ) );
    if ( x >= prologue )
      return prologue + ( ( x - prologue ) % period );
  }
  return x;
}

static float const * stbir__output_coefficients( stbir__sampler const * samp, int x )
{
  return samp->coefficients + (size_t)stbir__output_entry_index( samp, x ) * samp->coefficient_width;
}

static stbir__column_entry const * stbir__output_column_entry( stbir__sampler const * samp, int x )
{
  return stbir__column_entry_at( samp, stbir__output_entry_index( samp, x ) );
}

static void stbir__calculate_filters( stbir__sampler * samp )
{
  stbir_real in_pixels_radius = stbir__filter_radius_in_input_pixels( &samp->scale_info );
  stbir_real inv_scale = samp->scale_info.inv_scale;
  int input_full_size = samp->scale_info.input_full_size;
  int gather_num_contributors = samp->num_contributors;
  stbir__contributors * gather_contributors = samp->contributors;
  float * gather_coeffs = samp->coefficients;
  int gather_coefficient_width = samp->coefficient_width;
  stbir_real filter_support = in_pixels_radius / inv_scale;
  int filter_pixel_margin = samp->filter_pixel_margin;
  int input_end = input_full_size + filter_pixel_margin;

  if ( samp->shared_period )
    gather_coeffs += (size_t)samp->shared_prologue * gather_coefficient_width;

  stbir__calculate_coefficients_for_gather_downsample( -filter_pixel_margin, input_end, filter_support, &samp->scale_info, gather_coefficient_width, gather_contributors, gather_coeffs );

  if ( samp->shared_period )
    stbir__cleanup_shared_coefficients( samp );
  else
    stbir__cleanup_gathered_coefficients( &samp->extent_info, &samp->scale_info, gather_num_contributors, gather_contributors, gather_coeffs, gather_coefficient_width );
}

// =========================================================================
// Scanline uint8 sRGB decoder & encoder (unswizzled, RGB)
// =========================================================================

static float * stbir__decode_uint8_srgb( float * decodep, ptrdiff_t width_times_channels, void const * inputp )
{
  float STBIR_STREAMOUT_PTR(*) decode = decodep;
  float * decode_end = decode + width_times_channels;
  unsigned char const * input = (unsigned char const *)inputp;

  while ( ( decode_end - decode ) >= 4 )
  {
    decode[0] = stbir__srgb_uchar_to_linear_float[ input[0] ];
    decode[1] = stbir__srgb_uchar_to_linear_float[ input[1] ];
    decode[2] = stbir__srgb_uchar_to_linear_float[ input[2] ];
    decode[3] = stbir__srgb_uchar_to_linear_float[ input[3] ];
    decode += 4;
    input += 4;
  }

  STBIR_NO_UNROLL_LOOP_START
  while ( decode < decode_end )
  {
    STBIR_NO_UNROLL(decode);
    decode[0] = stbir__srgb_uchar_to_linear_float[ input[0] ];
    ++decode;
    ++input;
  }
  return decode_end;
}

#ifdef STBIR_SIMD
#define stbir__min_max_shift20( i, f ) \
  do { \
    stbir__simdf_max( f, f, stbir_simdf_casti(STBIR__CONSTI( STBIR_almost_zero )) ); \
    stbir__simdf_min( f, f, stbir_simdf_casti(STBIR__CONSTI( STBIR_almost_one  )) ); \
    stbir__simdi_32shr( i, stbir_simdi_castf( f ), 20 ); \
  } while(0)

#define stbir__linear_to_srgb_finish( i, f ) \
  do { \
    stbir__simdi temp; \
    stbir__simdi_32shr( temp, stbir_simdi_castf( f ), 12 ); \
    stbir__simdi_and( temp, temp, STBIR__CONSTI(STBIR_mantissa_mask) ); \
    stbir__simdi_or( temp, temp, STBIR__CONSTI(STBIR_topscale) ); \
    stbir__simdi_16madd( i, i, temp ); \
    stbir__simdi_32shr( i, i, 16 ); \
  } while(0)

#define stbir__simdi_srgb_lookup_one( v, temp ) \
  do { \
    temp.m128i_i128 = v; \
    temp.m128i_u32[0] = STBIR__SRGB8_TAB4( temp.m128i_i32[0] ); \
    temp.m128i_u32[1] = STBIR__SRGB8_TAB4( temp.m128i_i32[1] ); \
    temp.m128i_u32[2] = STBIR__SRGB8_TAB4( temp.m128i_i32[2] ); \
    temp.m128i_u32[3] = STBIR__SRGB8_TAB4( temp.m128i_i32[3] ); \
    v = temp.m128i_i128; \
  } while(0)

#define stbir__simdi_srgb_lookup4( v0, v1, v2, v3 ) \
  do { \
    stbir__simdi_u32 temp0, temp1, temp2, temp3; \
    stbir__simdi_srgb_lookup_one( v0, temp0 ); \
    stbir__simdi_srgb_lookup_one( v1, temp1 ); \
    stbir__simdi_srgb_lookup_one( v2, temp2 ); \
    stbir__simdi_srgb_lookup_one( v3, temp3 ); \
  } while(0)
#endif

static void stbir__encode_uint8_srgb( void * outputp, ptrdiff_t width_times_channels, float const * encode )
{
  unsigned char STBIR_SIMD_STREAMOUT_PTR(*) output = (unsigned char*) outputp;
  unsigned char * end_output = output + width_times_channels;

  #ifdef STBIR_SIMD
  STBIR_SIMD_NO_UNROLL_LOOP_START
  while ( ( end_output - output ) >= 16 )
  {
    stbir__simdf f0, f1, f2, f3;
    stbir__simdi i0, i1, i2, i3;
    STBIR_SIMD_NO_UNROLL(encode);

    stbir__simdf_load4_encode( f0, f1, f2, f3, encode );

    stbir__min_max_shift20( i0, f0 );
    stbir__min_max_shift20( i1, f1 );
    stbir__min_max_shift20( i2, f2 );
    stbir__min_max_shift20( i3, f3 );

    stbir__simdi_srgb_lookup4( i0, i1, i2, i3 );

    stbir__linear_to_srgb_finish( i0, f0 );
    stbir__linear_to_srgb_finish( i1, f1 );
    stbir__linear_to_srgb_finish( i2, f2 );
    stbir__linear_to_srgb_finish( i3, f3 );

    stbir__pack_and_store_16_u8( output, i0, i1, i2, i3 );

    encode += 16;
    output += 16;
  }
  #endif

  STBIR_SIMD_NO_UNROLL_LOOP_START
  while ( ( end_output - output ) >= 4 )
  {
    STBIR_SIMD_NO_UNROLL(encode);
    output[0] = stbir__linear_to_srgb_uchar( encode[0] );
    output[1] = stbir__linear_to_srgb_uchar( encode[1] );
    output[2] = stbir__linear_to_srgb_uchar( encode[2] );
    output[3] = stbir__linear_to_srgb_uchar( encode[3] );
    output += 4;
    encode += 4;
  }

  STBIR_NO_UNROLL_LOOP_START
  while ( output < end_output )
  {
    STBIR_NO_UNROLL(encode);
    output[0] = stbir__linear_to_srgb_uchar( encode[0] );
    ++output;
    ++encode;
  }
}

static void stbir__decode_scanline( stbir__info const * stbir_info, int n, float * output_buffer, stbir__column_slice const * slice )
{
  int row = stbir__edge_clamp( n, stbir_info->vertical.scale_info.input_full_size );
  int n0 = slice->in_n0;
  int n1 = slice->in_n1;
  ptrdiff_t width_times_channels = (ptrdiff_t)( n1 + 1 - n0 ) * STBIR__CHANNELS;
  char const * input_data = ( (char const *) stbir_info->input_data ) + (ptrdiff_t)( row * stbir_info->input_stride_bytes ) + (ptrdiff_t)n0 * STBIR__CHANNELS;
  float * last_decoded = stbir__decode_uint8_srgb( output_buffer, width_times_channels, input_data );
  float * range_end = output_buffer + width_times_channels + 2;

  STBIR_ASSERT( ( n0 >= 0 ) && ( n1 < stbir_info->horizontal.scale_info.input_full_size ) );

  while ( last_decoded < range_end )
    *last_decoded++ = 0.0f;
}

static void stbir__encode_scanline( stbir__info const * stbir_info, float const * encode_buffer, int row, stbir__column_slice const * slice )
{
  ptrdiff_t width_times_channels = (ptrdiff_t)slice->width * STBIR__CHANNELS;
  void * output_ptr = ( (char*) stbir_info->output_data ) + (ptrdiff_t)( row * stbir_info->output_stride_bytes ) + ( (size_t)slice->x0 * STBIR__CHANNELS );
  stbir__encode_uint8_srgb( output_ptr, width_times_channels, encode_buffer );
}

// =========================================================================
// 3-channel horizontal gather kernels
// =========================================================================

#define stbir__next_contributor() \
    decode_buffer += column->advance; \
    column = ( (stbir__column_entry const *)( ( (char const *)(column) ) + (entry_stride) ) );

#ifdef STBIR_SIMD

#define stbir__1_coeff_only()         \
    stbir__simdf tot, c, d;           \
    STBIR_SIMD_NO_UNROLL(decode);     \
    stbir__simdf_load1z( c, hc );     \
    stbir__simdf_0123to0001( c, c );  \
    stbir__simdf_load( d, decode );   \
    stbir__simdf_mult( tot, d, c );

#define stbir__2_coeff_only()         \
    stbir__simdf tot, c, cs, d;       \
    STBIR_SIMD_NO_UNROLL(decode);     \
    stbir__simdf_load2( cs, hc );     \
    stbir__simdf_0123to0000( c, cs ); \
    stbir__simdf_load( d, decode );   \
    stbir__simdf_mult( tot, d, c );   \
    stbir__simdf_0123to1111( c, cs ); \
    stbir__simdf_load( d, decode+3 ); \
    stbir__simdf_madd( tot, tot, d, c );

#define stbir__3_coeff_only()            \
    stbir__simdf tot, c, d, cs;          \
    STBIR_SIMD_NO_UNROLL(decode);        \
    stbir__simdf_load( cs, hc );         \
    stbir__simdf_0123to0000( c, cs );    \
    stbir__simdf_load( d, decode );      \
    stbir__simdf_mult( tot, d, c );      \
    stbir__simdf_0123to1111( c, cs );    \
    stbir__simdf_load( d, decode+3 );    \
    stbir__simdf_madd( tot, tot, d, c ); \
    stbir__simdf_0123to2222( c, cs );    \
    stbir__simdf_load( d, decode+6 );    \
    stbir__simdf_madd( tot, tot, d, c );

#define stbir__store_output_tiny()       \
    stbir__simdf_store2( output, tot );  \
    stbir__simdf_0123to2301( tot, tot ); \
    stbir__simdf_store1( output+2, tot );\
    stbir__next_contributor();           \
    output += 3;

#ifdef STBIR_SIMD8

#define stbir__4_coeff_start()                     \
    stbir__simdf8 tot0, tot1, c, cs; stbir__simdf t; \
    STBIR_SIMD_NO_UNROLL(decode);                  \
    stbir__simdf8_load4b( cs, hc );                \
    stbir__simdf8_0123to00001111( c, cs );         \
    stbir__simdf8_mult_mem( tot0, c, decode - 1 ); \
    stbir__simdf8_0123to22223333( c, cs );         \
    stbir__simdf8_mult_mem( tot1, c, decode+6 - 1 );

#define stbir__4_coeff_continue_from_4( ofs )      \
    STBIR_SIMD_NO_UNROLL(decode);                  \
    stbir__simdf8_load4b( cs, hc + (ofs) );        \
    stbir__simdf8_0123to00001111( c, cs );         \
    stbir__simdf8_madd_mem( tot0, tot0, c, decode+(ofs)*3 - 1 ); \
    stbir__simdf8_0123to22223333( c, cs );         \
    stbir__simdf8_madd_mem( tot1, tot1, c, decode+(ofs)*3 + 6 - 1 );

#define stbir__1_coeff_remnant( ofs )                          \
    STBIR_SIMD_NO_UNROLL(decode);                              \
    stbir__simdf_load1rep4( t, hc + (ofs) );                   \
    stbir__simdf8_madd_mem4( tot0, tot0, t, decode+(ofs)*3 - 1 );

#define stbir__2_coeff_remnant( ofs )                          \
    STBIR_SIMD_NO_UNROLL(decode);                              \
    stbir__simdf8_load4b( cs, hc + (ofs) - 2 );                \
    stbir__simdf8_0123to22223333( c, cs );                     \
    stbir__simdf8_madd_mem( tot0, tot0, c, decode+(ofs)*3 - 1 );

#define stbir__3_coeff_remnant( ofs )                            \
    STBIR_SIMD_NO_UNROLL(decode);                                \
    stbir__simdf8_load4b( cs, hc + (ofs) );                      \
    stbir__simdf8_0123to00001111( c, cs );                       \
    stbir__simdf8_madd_mem( tot0, tot0, c, decode+(ofs)*3 - 1 ); \
    stbir__simdf8_0123to2222( t, cs );                           \
    stbir__simdf8_madd_mem4( tot1, tot1, t, decode+(ofs)*3 + 6 - 1 );

#define stbir__period1_setup_4()  stbir__simdf8 P01, P23, cs; stbir__simdf8_load4b( cs, hc ); stbir__simdf8_0123to00001111( P01, cs ); stbir__simdf8_0123to22223333( P23, cs );
#define stbir__period1_setup_8()  stbir__simdf8 P45, P67; stbir__period1_setup_4() stbir__simdf8_load4b( cs, hc + 4 ); stbir__simdf8_0123to00001111( P45, cs ); stbir__simdf8_0123to22223333( P67, cs );
#define stbir__period1_setup_11() stbir__simdf8 P89; stbir__simdf PR; stbir__period1_setup_8() stbir__simdf8_load4b( cs, hc + 8 ); stbir__simdf8_0123to00001111( P89, cs ); stbir__simdf8_0123to2222( PR, cs );
#define stbir__period1_setup_12() stbir__simdf8 P89, PAB; stbir__period1_setup_8() stbir__simdf8_load4b( cs, hc + 8 ); stbir__simdf8_0123to00001111( P89, cs ); stbir__simdf8_0123to22223333( PAB, cs );
#define stbir__period1_setup_16() stbir__simdf8 PCD, PEF; stbir__period1_setup_12() stbir__simdf8_load4b( cs, hc + 12 ); stbir__simdf8_0123to00001111( PCD, cs ); stbir__simdf8_0123to22223333( PEF, cs );

#define stbir__period1_4_coeff_start()                       \
    stbir__simdf8 tot0, tot1; stbir__simdf t;                \
    STBIR_SIMD_NO_UNROLL(decode);                            \
    stbir__simdf8_mult_mem( tot0, P01, decode - 1 );         \
    stbir__simdf8_mult_mem( tot1, P23, decode + 6 - 1 );

#define stbir__period1_4_coeff_continue()                          \
    stbir__simdf8_madd_mem( tot0, tot0, P45, decode + 12 - 1 );    \
    stbir__simdf8_madd_mem( tot1, tot1, P67, decode + 18 - 1 );
#define stbir__period1_4_coeff_continue2()                         \
    stbir__simdf8_madd_mem( tot0, tot0, P89, decode + 24 - 1 );    \
    stbir__simdf8_madd_mem( tot1, tot1, PAB, decode + 30 - 1 );
#define stbir__period1_4_coeff_continue3()                         \
    stbir__simdf8_madd_mem( tot0, tot0, PCD, decode + 36 - 1 );    \
    stbir__simdf8_madd_mem( tot1, tot1, PEF, decode + 42 - 1 );

#define stbir__period1_3_coeff_remnant( ofs )                          \
    stbir__simdf8_madd_mem( tot0, tot0, P89, decode + (ofs) * 3 - 1 ); \
    stbir__simdf8_madd_mem4( tot1, tot1, PR, decode + (ofs) * 3 + 6 - 1 );

#define stbir__period1_store_output()                                       \
    stbir__simdf8_add( tot0, tot0, tot1 );                                  \
    stbir__simdf_0123to1230( t, stbir__if_simdf8_cast_to_simdf4( tot0 ) );  \
    stbir__simdf8_add4halves( t, t, tot0 );                                 \
    decode_buffer += advance;                                               \
    output += 3;                                                            \
    if ( output < output_end )                                              \
    {                                                                       \
      stbir__simdf_store( output-3, t );                                    \
      continue;                                                             \
    }                                                                       \
    { stbir__simdf tt; stbir__simdf_0123to2301( tt, t );                    \
    stbir__simdf_store2( output-3, t );                                     \
    stbir__simdf_store1( output+2-3, tt ); }                                \
    break;

#define stbir__store_output()                                              \
    stbir__simdf8_add( tot0, tot0, tot1 );                                 \
    stbir__simdf_0123to1230( t, stbir__if_simdf8_cast_to_simdf4( tot0 ) ); \
    stbir__simdf8_add4halves( t, t, tot0 );                                \
    stbir__next_contributor();                                             \
    output += 3;                                                           \
    if ( output < output_end )                                             \
    {                                                                      \
      stbir__simdf_store( output-3, t );                                   \
      continue;                                                            \
    }                                                                      \
    { stbir__simdf tt; stbir__simdf_0123to2301( tt, t );                   \
    stbir__simdf_store2( output-3, t );                                    \
    stbir__simdf_store1( output+2-3, tt ); }                               \
    break;

#else // SSE2 / NEON

#define stbir__4_coeff_start()                  \
    stbir__simdf tot0, tot1, tot2, c, cs;       \
    STBIR_SIMD_NO_UNROLL(decode);               \
    stbir__simdf_load( cs, hc );                \
    stbir__simdf_0123to0001( c, cs );           \
    stbir__simdf_mult_mem( tot0, c, decode );   \
    stbir__simdf_0123to1122( c, cs );           \
    stbir__simdf_mult_mem( tot1, c, decode+4 ); \
    stbir__simdf_0123to2333( c, cs );           \
    stbir__simdf_mult_mem( tot2, c, decode+8 );

#define stbir__4_coeff_continue_from_4( ofs )                 \
    STBIR_SIMD_NO_UNROLL(decode);                             \
    stbir__simdf_load( cs, hc + (ofs) );                      \
    stbir__simdf_0123to0001( c, cs );                         \
    stbir__simdf_madd_mem( tot0, tot0, c, decode+(ofs)*3 );   \
    stbir__simdf_0123to1122( c, cs );                         \
    stbir__simdf_madd_mem( tot1, tot1, c, decode+(ofs)*3+4 ); \
    stbir__simdf_0123to2333( c, cs );                         \
    stbir__simdf_madd_mem( tot2, tot2, c, decode+(ofs)*3+8 );

#define stbir__1_coeff_remnant( ofs )         \
    STBIR_SIMD_NO_UNROLL(decode);             \
    stbir__simdf_load1z( c, hc + (ofs) );     \
    stbir__simdf_0123to0001( c, c );          \
    stbir__simdf_madd_mem( tot0, tot0, c, decode+(ofs)*3 );

#define stbir__2_coeff_remnant( ofs )                       \
    { stbir__simdf d;                                       \
    STBIR_SIMD_NO_UNROLL(decode);                           \
    stbir__simdf_load2z( cs, hc + (ofs) );                  \
    stbir__simdf_0123to0001( c, cs );                       \
    stbir__simdf_madd_mem( tot0, tot0, c, decode+(ofs)*3 ); \
    stbir__simdf_0123to1122( c, cs );                       \
    stbir__simdf_load2z( d, decode+(ofs)*3+4 );             \
    stbir__simdf_madd( tot1, tot1, c, d ); }

#define stbir__3_coeff_remnant( ofs )                         \
    { stbir__simdf d;                                         \
    STBIR_SIMD_NO_UNROLL(decode);                             \
    stbir__simdf_load( cs, hc + (ofs) );                      \
    stbir__simdf_0123to0001( c, cs );                         \
    stbir__simdf_madd_mem( tot0, tot0, c, decode+(ofs)*3 );   \
    stbir__simdf_0123to1122( c, cs );                         \
    stbir__simdf_madd_mem( tot1, tot1, c, decode+(ofs)*3+4 ); \
    stbir__simdf_0123to2222( c, cs );                         \
    stbir__simdf_load1z( d, decode+(ofs)*3+8 );               \
    stbir__simdf_madd( tot2, tot2, c, d ); }

#define stbir__period1_setup_4()  stbir__simdf P0a, P0b, P0c, cs; stbir__simdf_load( cs, hc ); stbir__simdf_0123to0001( P0a, cs ); stbir__simdf_0123to1122( P0b, cs ); stbir__simdf_0123to2333( P0c, cs );
#define stbir__period1_setup_8()  stbir__simdf P1a, P1b, P1c; stbir__period1_setup_4() stbir__simdf_load( cs, hc + 4 ); stbir__simdf_0123to0001( P1a, cs ); stbir__simdf_0123to1122( P1b, cs ); stbir__simdf_0123to2333( P1c, cs );
#define stbir__period1_setup_11() stbir__simdf PR3a, PR3b, PR3c; stbir__period1_setup_8() stbir__simdf_load( cs, hc + 8 ); stbir__simdf_0123to0001( PR3a, cs ); stbir__simdf_0123to1122( PR3b, cs ); stbir__simdf_0123to2222( PR3c, cs );
#define stbir__period1_setup_12() stbir__simdf P2a, P2b, P2c; stbir__period1_setup_8() stbir__simdf_load( cs, hc + 8 ); stbir__simdf_0123to0001( P2a, cs ); stbir__simdf_0123to1122( P2b, cs ); stbir__simdf_0123to2333( P2c, cs );
#define stbir__period1_setup_16() stbir__simdf P3a, P3b, P3c; stbir__period1_setup_12() stbir__simdf_load( cs, hc + 12 ); stbir__simdf_0123to0001( P3a, cs ); stbir__simdf_0123to1122( P3b, cs ); stbir__simdf_0123to2333( P3c, cs );

#define stbir__period1_4_coeff_start()                 \
    stbir__simdf tot0, tot1, tot2, c;                  \
    STBIR_SIMD_NO_UNROLL(decode);                      \
    stbir__simdf_mult_mem( tot0, P0a, decode );        \
    stbir__simdf_mult_mem( tot1, P0b, decode + 4 );    \
    stbir__simdf_mult_mem( tot2, P0c, decode + 8 );

#define stbir__period1_4_coeff_continue()                    \
    stbir__simdf_madd_mem( tot0, tot0, P1a, decode + 12 );   \
    stbir__simdf_madd_mem( tot1, tot1, P1b, decode + 16 );   \
    stbir__simdf_madd_mem( tot2, tot2, P1c, decode + 20 );
#define stbir__period1_4_coeff_continue2()                   \
    stbir__simdf_madd_mem( tot0, tot0, P2a, decode + 24 );   \
    stbir__simdf_madd_mem( tot1, tot1, P2b, decode + 28 );   \
    stbir__simdf_madd_mem( tot2, tot2, P2c, decode + 32 );
#define stbir__period1_4_coeff_continue3()                   \
    stbir__simdf_madd_mem( tot0, tot0, P3a, decode + 36 );   \
    stbir__simdf_madd_mem( tot1, tot1, P3b, decode + 40 );   \
    stbir__simdf_madd_mem( tot2, tot2, P3c, decode + 44 );

#define stbir__period1_3_coeff_remnant( ofs )                          \
    { stbir__simdf d;                                                  \
    stbir__simdf_madd_mem( tot0, tot0, PR3a, decode + (ofs) * 3 );     \
    stbir__simdf_madd_mem( tot1, tot1, PR3b, decode + (ofs) * 3 + 4 ); \
    stbir__simdf_load1z( d, decode + (ofs) * 3 + 8 );                  \
    stbir__simdf_madd( tot2, tot2, PR3c, d ); }

#define stbir__period1_store_output()                  \
    stbir__simdf_0123ABCDto3ABx( c, tot0, tot1 );      \
    stbir__simdf_0123ABCDto23Ax( cs, tot1, tot2 );     \
    stbir__simdf_0123to1230( tot2, tot2 );             \
    stbir__simdf_add( tot0, tot0, cs );                \
    stbir__simdf_add( c, c, tot2 );                    \
    stbir__simdf_add( tot0, tot0, c );                 \
    decode_buffer += advance;                          \
    output += 3;                                       \
    if ( output < output_end )                         \
    {                                                  \
      stbir__simdf_store( output-3, tot0 );            \
      continue;                                        \
    }                                                  \
    stbir__simdf_0123to2301( tot1, tot0 );             \
    stbir__simdf_store2( output-3, tot0 );             \
    stbir__simdf_store1( output+2-3, tot1 );           \
    break;

#define stbir__store_output()                       \
    stbir__simdf_0123ABCDto3ABx( c, tot0, tot1 );   \
    stbir__simdf_0123ABCDto23Ax( cs, tot1, tot2 );  \
    stbir__simdf_0123to1230( tot2, tot2 );          \
    stbir__simdf_add( tot0, tot0, cs );             \
    stbir__simdf_add( c, c, tot2 );                 \
    stbir__simdf_add( tot0, tot0, c );              \
    stbir__next_contributor();                      \
    output += 3;                                    \
    if ( output < output_end )                      \
    {                                               \
      stbir__simdf_store( output-3, tot0 );         \
      continue;                                     \
    }                                               \
    stbir__simdf_0123to2301( tot1, tot0 );          \
    stbir__simdf_store2( output-3, tot0 );          \
    stbir__simdf_store1( output+2-3, tot1 );        \
    break;

#endif // STBIR_SIMD8

#else // scalar horizontal 3ch

#define stbir__1_coeff_only()  \
    float tot0, tot1, tot2, c; \
    c = hc[0];                 \
    tot0 = decode[0]*c;        \
    tot1 = decode[1]*c;        \
    tot2 = decode[2]*c;

#define stbir__2_coeff_only()  \
    float tot0, tot1, tot2, c; \
    c = hc[0];                 \
    tot0 = decode[0]*c;        \
    tot1 = decode[1]*c;        \
    tot2 = decode[2]*c;        \
    c = hc[1];                 \
    tot0 += decode[3]*c;       \
    tot1 += decode[4]*c;       \
    tot2 += decode[5]*c;

#define stbir__3_coeff_only()  \
    float tot0, tot1, tot2, c; \
    c = hc[0];                 \
    tot0 = decode[0]*c;        \
    tot1 = decode[1]*c;        \
    tot2 = decode[2]*c;        \
    c = hc[1];                 \
    tot0 += decode[3]*c;       \
    tot1 += decode[4]*c;       \
    tot2 += decode[5]*c;       \
    c = hc[2];                 \
    tot0 += decode[6]*c;       \
    tot1 += decode[7]*c;       \
    tot2 += decode[8]*c;

#define stbir__store_output_tiny() \
    output[0] = tot0;              \
    output[1] = tot1;              \
    output[2] = tot2;              \
    stbir__next_contributor();     \
    output += 3;

#define stbir__4_coeff_start() \
    float tota0,tota1,tota2,totb0,totb1,totb2,totc0,totc1,totc2,totd0,totd1,totd2,c; \
    c = hc[0]; tota0 = decode[0]*c; tota1 = decode[1]*c; tota2 = decode[2]*c; \
    c = hc[1]; totb0 = decode[3]*c; totb1 = decode[4]*c; totb2 = decode[5]*c; \
    c = hc[2]; totc0 = decode[6]*c; totc1 = decode[7]*c; totc2 = decode[8]*c; \
    c = hc[3]; totd0 = decode[9]*c; totd1 = decode[10]*c; totd2 = decode[11]*c;

#define stbir__4_coeff_continue_from_4( ofs ) \
    c = hc[0+(ofs)]; tota0 += decode[0+(ofs)*3]*c; tota1 += decode[1+(ofs)*3]*c; tota2 += decode[2+(ofs)*3]*c; \
    c = hc[1+(ofs)]; totb0 += decode[3+(ofs)*3]*c; totb1 += decode[4+(ofs)*3]*c; totb2 += decode[5+(ofs)*3]*c; \
    c = hc[2+(ofs)]; totc0 += decode[6+(ofs)*3]*c; totc1 += decode[7+(ofs)*3]*c; totc2 += decode[8+(ofs)*3]*c; \
    c = hc[3+(ofs)]; totd0 += decode[9+(ofs)*3]*c; totd1 += decode[10+(ofs)*3]*c; totd2 += decode[11+(ofs)*3]*c;

#define stbir__1_coeff_remnant( ofs ) \
    c = hc[0+(ofs)]; tota0 += decode[0+(ofs)*3]*c; tota1 += decode[1+(ofs)*3]*c; tota2 += decode[2+(ofs)*3]*c;

#define stbir__2_coeff_remnant( ofs ) \
    c = hc[0+(ofs)]; tota0 += decode[0+(ofs)*3]*c; tota1 += decode[1+(ofs)*3]*c; tota2 += decode[2+(ofs)*3]*c; \
    c = hc[1+(ofs)]; totb0 += decode[3+(ofs)*3]*c; totb1 += decode[4+(ofs)*3]*c; totb2 += decode[5+(ofs)*3]*c;

#define stbir__3_coeff_remnant( ofs ) \
    c = hc[0+(ofs)]; tota0 += decode[0+(ofs)*3]*c; tota1 += decode[1+(ofs)*3]*c; tota2 += decode[2+(ofs)*3]*c; \
    c = hc[1+(ofs)]; totb0 += decode[3+(ofs)*3]*c; totb1 += decode[4+(ofs)*3]*c; totb2 += decode[5+(ofs)*3]*c; \
    c = hc[2+(ofs)]; totc0 += decode[6+(ofs)*3]*c; totc1 += decode[7+(ofs)*3]*c; totc2 += decode[8+(ofs)*3]*c;

#define stbir__store_output()                \
    output[0] = (tota0+totc0)+(totb0+totd0); \
    output[1] = (tota1+totc1)+(totb1+totd1); \
    output[2] = (tota2+totc2)+(totb2+totd2); \
    stbir__next_contributor();               \
    output += 3;

#endif // STBIR_SIMD

#define STBIR__DEF_HGATHER_FIXED( NAME, BODY ) \
static void NAME( float * output_buffer, unsigned int output_sub_size, float const * decode_buffer, stbir__column_entry const * column, int entry_stride ) \
{ \
  float const * output_end = output_buffer + (ptrdiff_t)output_sub_size * STBIR__CHANNELS; \
  float STBIR_SIMD_STREAMOUT_PTR(*) output = output_buffer; \
  STBIR_SIMD_NO_UNROLL_LOOP_START \
  do { \
    float const * decode = decode_buffer; \
    float const * hc = column->coefficients; \
    BODY \
  } while ( output < output_end ); \
}

STBIR__DEF_HGATHER_FIXED( stbir__hg_1,  stbir__1_coeff_only(); stbir__store_output_tiny(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_2,  stbir__2_coeff_only(); stbir__store_output_tiny(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_3,  stbir__3_coeff_only(); stbir__store_output_tiny(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_4,  stbir__4_coeff_start(); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_5,  stbir__4_coeff_start(); stbir__1_coeff_remnant(4); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_6,  stbir__4_coeff_start(); stbir__2_coeff_remnant(4); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_7,  stbir__4_coeff_start(); stbir__3_coeff_remnant(4); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_8,  stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_9,  stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__1_coeff_remnant(8); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_10, stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__2_coeff_remnant(8); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_11, stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__3_coeff_remnant(8); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_12, stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__4_coeff_continue_from_4(8); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_13, stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__4_coeff_continue_from_4(8); stbir__1_coeff_remnant(12); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_14, stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__4_coeff_continue_from_4(8); stbir__2_coeff_remnant(12); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_15, stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__4_coeff_continue_from_4(8); stbir__3_coeff_remnant(12); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_16, stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__4_coeff_continue_from_4(8); stbir__4_coeff_continue_from_4(12); stbir__store_output(); )
STBIR__DEF_HGATHER_FIXED( stbir__hg_17, stbir__4_coeff_start(); stbir__4_coeff_continue_from_4(4); stbir__4_coeff_continue_from_4(8); stbir__4_coeff_continue_from_4(12); stbir__1_coeff_remnant(16); stbir__store_output(); )

#define STBIR__DEF_HGATHER_N( NAME, SUB, REMNANT ) \
static void NAME( float * output_buffer, unsigned int output_sub_size, float const * decode_buffer, stbir__column_entry const * column, int entry_stride ) \
{ \
  float const * output_end = output_buffer + (ptrdiff_t)output_sub_size * STBIR__CHANNELS; \
  float STBIR_SIMD_STREAMOUT_PTR(*) output = output_buffer; \
  STBIR_SIMD_NO_UNROLL_LOOP_START \
  do { \
    float const * decode = decode_buffer; \
    int n = ( column->width - (SUB) + 3 ) >> 2; \
    float const * hc = column->coefficients; \
    stbir__4_coeff_start(); \
    STBIR_SIMD_NO_UNROLL_LOOP_START \
    do { \
      hc += 4; \
      decode += STBIR__CHANNELS * 4; \
      stbir__4_coeff_continue_from_4( 0 ); \
      --n; \
    } while ( n > 0 ); \
    REMNANT \
    stbir__store_output(); \
  } while ( output < output_end ); \
}

STBIR__DEF_HGATHER_N( stbir__hg_n_mod0, 4, )
STBIR__DEF_HGATHER_N( stbir__hg_n_mod1, 5, stbir__1_coeff_remnant( 4 ); )
STBIR__DEF_HGATHER_N( stbir__hg_n_mod2, 6, stbir__2_coeff_remnant( 4 ); )
STBIR__DEF_HGATHER_N( stbir__hg_n_mod3, 7, stbir__3_coeff_remnant( 4 ); )

#ifdef stbir__period1_setup_4
#define STBIR__DEF_HGATHER_P1( NAME, SETUP, BODY ) \
static void NAME( float * output_buffer, unsigned int output_sub_size, float const * decode_buffer, stbir__column_entry const * column, int entry_stride ) \
{ \
  float const * output_end = output_buffer + (ptrdiff_t)output_sub_size * STBIR__CHANNELS; \
  float STBIR_SIMD_STREAMOUT_PTR(*) output = output_buffer; \
  float const * hc = column->coefficients; \
  int advance = column->advance; \
  SETUP \
  STBIR__UNUSED( entry_stride ); \
  STBIR_SIMD_NO_UNROLL_LOOP_START \
  do { \
    float const * decode = decode_buffer; \
    BODY \
    stbir__period1_store_output(); \
  } while ( output < output_end ); \
}

// Only widths 8 (2:1), 11 (3:1), and 16 (4:1) are reachable under Mitchell downsampling <= 17 taps.
STBIR__DEF_HGATHER_P1( stbir__hg_p1_8,  stbir__period1_setup_8(),  stbir__period1_4_coeff_start(); stbir__period1_4_coeff_continue(); )
STBIR__DEF_HGATHER_P1( stbir__hg_p1_11, stbir__period1_setup_11(), stbir__period1_4_coeff_start(); stbir__period1_4_coeff_continue(); stbir__period1_3_coeff_remnant(8); )
STBIR__DEF_HGATHER_P1( stbir__hg_p1_16, stbir__period1_setup_16(), stbir__period1_4_coeff_start(); stbir__period1_4_coeff_continue(); stbir__period1_4_coeff_continue2(); stbir__period1_4_coeff_continue3(); )

static stbir__horizontal_gather_channels_func * const stbir__hg_period1_funcs[18] = {
  0, 0, 0, 0,
  0, 0, 0, 0,
  stbir__hg_p1_8, 0, 0,
  stbir__hg_p1_11, 0, 0, 0, 0,
  stbir__hg_p1_16, 0
};
#else
static stbir__horizontal_gather_channels_func * const stbir__hg_period1_funcs[18] = { 0 };
#endif

static stbir__horizontal_gather_channels_func * const stbir__hg_n_coeffs_funcs[4] = {
  stbir__hg_n_mod0, stbir__hg_n_mod1, stbir__hg_n_mod2, stbir__hg_n_mod3
};

static stbir__horizontal_gather_channels_func * const stbir__hg_funcs[17] = {
  stbir__hg_1,  stbir__hg_2,  stbir__hg_3,  stbir__hg_4,
  stbir__hg_5,  stbir__hg_6,  stbir__hg_7,  stbir__hg_8,
  stbir__hg_9,  stbir__hg_10, stbir__hg_11, stbir__hg_12,
  stbir__hg_13, stbir__hg_14, stbir__hg_15, stbir__hg_16,
  stbir__hg_17
};

// =========================================================================
// Vertical gather kernels (1..8 taps, first & continue)
// =========================================================================

#define STBIR__DO(...) __VA_ARGS__
#define STBIR__SKIP(...)

#ifdef STBIR_SIMD

#define STBIR__VG_FIRST_X() \
  stbir__simdfX_load( r0, input0 ); stbir__simdfX_load( r1, input0+stbir__simdfX_float_count ); stbir__simdfX_load( r2, input0+(2*stbir__simdfX_float_count) ); stbir__simdfX_load( r3, input0+(3*stbir__simdfX_float_count) ); \
  stbir__simdfX_mult( o0, r0, c0 ); stbir__simdfX_mult( o1, r1, c0 ); stbir__simdfX_mult( o2, r2, c0 ); stbir__simdfX_mult( o3, r3, c0 );

#define STBIR__VG_CONT_X() \
  stbir__simdfX_load( o0, output ); stbir__simdfX_load( o1, output+stbir__simdfX_float_count ); stbir__simdfX_load( o2, output+(2*stbir__simdfX_float_count) ); stbir__simdfX_load( o3, output+(3*stbir__simdfX_float_count) ); \
  stbir__simdfX_load( r0, input0 ); stbir__simdfX_load( r1, input0+stbir__simdfX_float_count ); stbir__simdfX_load( r2, input0+(2*stbir__simdfX_float_count) ); stbir__simdfX_load( r3, input0+(3*stbir__simdfX_float_count) ); \
  stbir__simdfX_madd( o0, o0, r0, c0 ); stbir__simdfX_madd( o1, o1, r1, c0 ); stbir__simdfX_madd( o2, o2, r2, c0 ); stbir__simdfX_madd( o3, o3, r3, c0 );

#define STBIR__VG_TAP_X( INP, C ) \
  stbir__simdfX_load( r0, INP ); stbir__simdfX_load( r1, INP+stbir__simdfX_float_count ); stbir__simdfX_load( r2, INP+(2*stbir__simdfX_float_count) ); stbir__simdfX_load( r3, INP+(3*stbir__simdfX_float_count) ); \
  stbir__simdfX_madd( o0, o0, r0, C ); stbir__simdfX_madd( o1, o1, r1, C ); stbir__simdfX_madd( o2, o2, r2, C ); stbir__simdfX_madd( o3, o3, r3, C );

#define STBIR__VG_FIRST_4() \
  stbir__simdf_load( r0, input0 ); stbir__simdf_mult( o0, r0, stbir__simdfX_cast_to_simdf4( c0 ) );

#define STBIR__VG_CONT_4() \
  stbir__simdf_load( o0, output ); stbir__simdf_load( r0, input0 ); stbir__simdf_madd( o0, o0, r0, stbir__simdfX_cast_to_simdf4( c0 ) );

#define STBIR__VG_TAP_4( INP, C ) \
  stbir__simdf_load( r0, INP ); stbir__simdf_madd( o0, o0, r0, stbir__simdfX_cast_to_simdf4( C ) );

#define STBIR__VG_FIRST_1() o0 = input0[0] * c0s;
#define STBIR__VG_CONT_1()  o0 = output[0] + input0[0] * c0s;

#define STBIR__DEF_VERTICAL_GATHER( NAME, STEP0_X, STEP0_4, STEP0_1, COPY1, IF1, IF2, IF3, IF4, IF5, IF6, IF7 ) \
static void NAME( float * outputp, float const * vertical_coefficients, float const ** inputs, float const * input0_end ) \
{ \
  float STBIR_SIMD_STREAMOUT_PTR(*) output = outputp; \
  float const * input0 = inputs[0]; float c0s = vertical_coefficients[0]; \
  IF1( float const * input1 = inputs[1]; float c1s = vertical_coefficients[1]; ) \
  IF2( float const * input2 = inputs[2]; float c2s = vertical_coefficients[2]; ) \
  IF3( float const * input3 = inputs[3]; float c3s = vertical_coefficients[3]; ) \
  IF4( float const * input4 = inputs[4]; float c4s = vertical_coefficients[4]; ) \
  IF5( float const * input5 = inputs[5]; float c5s = vertical_coefficients[5]; ) \
  IF6( float const * input6 = inputs[6]; float c6s = vertical_coefficients[6]; ) \
  IF7( float const * input7 = inputs[7]; float c7s = vertical_coefficients[7]; ) \
  COPY1( if ( ( c0s >= (1.0f - 0.000001f) ) && ( c0s <= (1.0f + 0.000001f) ) ) { STBIR_MEMCPY( output, input0, (size_t)((char const*)input0_end - (char const*)input0) ); return; } ) \
  { \
    stbir__simdfX c0 = stbir__simdf_frepX( c0s ); \
    IF1( stbir__simdfX c1 = stbir__simdf_frepX( c1s ); ) \
    IF2( stbir__simdfX c2 = stbir__simdf_frepX( c2s ); ) \
    IF3( stbir__simdfX c3 = stbir__simdf_frepX( c3s ); ) \
    IF4( stbir__simdfX c4 = stbir__simdf_frepX( c4s ); ) \
    IF5( stbir__simdfX c5 = stbir__simdf_frepX( c5s ); ) \
    IF6( stbir__simdfX c6 = stbir__simdf_frepX( c6s ); ) \
    IF7( stbir__simdfX c7 = stbir__simdf_frepX( c7s ); ) \
    STBIR_SIMD_NO_UNROLL_LOOP_START \
    while ( ( (char const*)input0_end - (char const*)input0 ) >= (16*stbir__simdfX_float_count) ) \
    { \
      stbir__simdfX o0, o1, o2, o3, r0, r1, r2, r3; \
      STBIR_SIMD_NO_UNROLL(output); \
      stbir__prefetch( input0 + (16*stbir__simdfX_float_count) ); \
      IF1( stbir__prefetch( input1 + (16*stbir__simdfX_float_count) ); ) \
      IF2( stbir__prefetch( input2 + (16*stbir__simdfX_float_count) ); ) \
      IF3( stbir__prefetch( input3 + (16*stbir__simdfX_float_count) ); ) \
      IF4( stbir__prefetch( input4 + (16*stbir__simdfX_float_count) ); ) \
      IF5( stbir__prefetch( input5 + (16*stbir__simdfX_float_count) ); ) \
      IF6( stbir__prefetch( input6 + (16*stbir__simdfX_float_count) ); ) \
      IF7( stbir__prefetch( input7 + (16*stbir__simdfX_float_count) ); ) \
      STEP0_X() \
      IF1( STBIR__VG_TAP_X( input1, c1 ) ) \
      IF2( STBIR__VG_TAP_X( input2, c2 ) ) \
      IF3( STBIR__VG_TAP_X( input3, c3 ) ) \
      IF4( STBIR__VG_TAP_X( input4, c4 ) ) \
      IF5( STBIR__VG_TAP_X( input5, c5 ) ) \
      IF6( STBIR__VG_TAP_X( input6, c6 ) ) \
      IF7( STBIR__VG_TAP_X( input7, c7 ) ) \
      stbir__simdfX_store( output, o0 ); stbir__simdfX_store( output+stbir__simdfX_float_count, o1 ); \
      stbir__simdfX_store( output+(2*stbir__simdfX_float_count), o2 ); stbir__simdfX_store( output+(3*stbir__simdfX_float_count), o3 ); \
      output += (4*stbir__simdfX_float_count); \
      input0 += (4*stbir__simdfX_float_count); \
      IF1( input1 += (4*stbir__simdfX_float_count); ) \
      IF2( input2 += (4*stbir__simdfX_float_count); ) \
      IF3( input3 += (4*stbir__simdfX_float_count); ) \
      IF4( input4 += (4*stbir__simdfX_float_count); ) \
      IF5( input5 += (4*stbir__simdfX_float_count); ) \
      IF6( input6 += (4*stbir__simdfX_float_count); ) \
      IF7( input7 += (4*stbir__simdfX_float_count); ) \
    } \
    STBIR_SIMD_NO_UNROLL_LOOP_START \
    while ( ( (char const*)input0_end - (char const*)input0 ) >= 16 ) \
    { \
      stbir__simdf o0, r0; \
      STBIR_SIMD_NO_UNROLL(output); \
      STEP0_4() \
      IF1( STBIR__VG_TAP_4( input1, c1 ) ) \
      IF2( STBIR__VG_TAP_4( input2, c2 ) ) \
      IF3( STBIR__VG_TAP_4( input3, c3 ) ) \
      IF4( STBIR__VG_TAP_4( input4, c4 ) ) \
      IF5( STBIR__VG_TAP_4( input5, c5 ) ) \
      IF6( STBIR__VG_TAP_4( input6, c6 ) ) \
      IF7( STBIR__VG_TAP_4( input7, c7 ) ) \
      stbir__simdf_store( output, o0 ); \
      output += 4; input0 += 4; \
      IF1( input1 += 4; ) IF2( input2 += 4; ) IF3( input3 += 4; ) IF4( input4 += 4; ) \
      IF5( input5 += 4; ) IF6( input6 += 4; ) IF7( input7 += 4; ) \
    } \
  } \
  STBIR_NO_UNROLL_LOOP_START \
  while ( input0 < input0_end ) \
  { \
    float o0; \
    STBIR_NO_UNROLL(output); \
    STEP0_1() \
    IF1( o0 += input1[0] * c1s; ) \
    IF2( o0 += input2[0] * c2s; ) \
    IF3( o0 += input3[0] * c3s; ) \
    IF4( o0 += input4[0] * c4s; ) \
    IF5( o0 += input5[0] * c5s; ) \
    IF6( o0 += input6[0] * c6s; ) \
    IF7( o0 += input7[0] * c7s; ) \
    output[0] = o0; \
    ++output; ++input0; \
    IF1( ++input1; ) IF2( ++input2; ) IF3( ++input3; ) IF4( ++input4; ) \
    IF5( ++input5; ) IF6( ++input6; ) IF7( ++input7; ) \
  } \
}

#else // scalar vertical gather

#define STBIR__VG_FIRST_X()
#define STBIR__VG_CONT_X()
#define STBIR__VG_FIRST_4() o0 = input0[0] * c0s; o1 = input0[1] * c0s; o2 = input0[2] * c0s; o3 = input0[3] * c0s;
#define STBIR__VG_CONT_4()  o0 = output[0] + input0[0] * c0s; o1 = output[1] + input0[1] * c0s; o2 = output[2] + input0[2] * c0s; o3 = output[3] + input0[3] * c0s;
#define STBIR__VG_FIRST_1() o0 = input0[0] * c0s;
#define STBIR__VG_CONT_1()  o0 = output[0] + input0[0] * c0s;

#define STBIR__DEF_VERTICAL_GATHER( NAME, STEP0_X, STEP0_4, STEP0_1, COPY1, IF1, IF2, IF3, IF4, IF5, IF6, IF7 ) \
static void NAME( float * outputp, float const * vertical_coefficients, float const ** inputs, float const * input0_end ) \
{ \
  float STBIR_SIMD_STREAMOUT_PTR(*) output = outputp; \
  float const * input0 = inputs[0]; float c0s = vertical_coefficients[0]; \
  IF1( float const * input1 = inputs[1]; float c1s = vertical_coefficients[1]; ) \
  IF2( float const * input2 = inputs[2]; float c2s = vertical_coefficients[2]; ) \
  IF3( float const * input3 = inputs[3]; float c3s = vertical_coefficients[3]; ) \
  IF4( float const * input4 = inputs[4]; float c4s = vertical_coefficients[4]; ) \
  IF5( float const * input5 = inputs[5]; float c5s = vertical_coefficients[5]; ) \
  IF6( float const * input6 = inputs[6]; float c6s = vertical_coefficients[6]; ) \
  IF7( float const * input7 = inputs[7]; float c7s = vertical_coefficients[7]; ) \
  COPY1( if ( ( c0s >= (1.0f - 0.000001f) ) && ( c0s <= (1.0f + 0.000001f) ) ) { STBIR_MEMCPY( output, input0, (size_t)((char const*)input0_end - (char const*)input0) ); return; } ) \
  STBIR_NO_UNROLL_LOOP_START \
  while ( ( (char const*)input0_end - (char const*)input0 ) >= 16 ) \
  { \
    float o0, o1, o2, o3; \
    STBIR_NO_UNROLL(output); \
    STEP0_4() \
    IF1( o0 += input1[0]*c1s; o1 += input1[1]*c1s; o2 += input1[2]*c1s; o3 += input1[3]*c1s; ) \
    IF2( o0 += input2[0]*c2s; o1 += input2[1]*c2s; o2 += input2[2]*c2s; o3 += input2[3]*c2s; ) \
    IF3( o0 += input3[0]*c3s; o1 += input3[1]*c3s; o2 += input3[2]*c3s; o3 += input3[3]*c3s; ) \
    IF4( o0 += input4[0]*c4s; o1 += input4[1]*c4s; o2 += input4[2]*c4s; o3 += input4[3]*c4s; ) \
    IF5( o0 += input5[0]*c5s; o1 += input5[1]*c5s; o2 += input5[2]*c5s; o3 += input5[3]*c5s; ) \
    IF6( o0 += input6[0]*c6s; o1 += input6[1]*c6s; o2 += input6[2]*c6s; o3 += input6[3]*c6s; ) \
    IF7( o0 += input7[0]*c7s; o1 += input7[1]*c7s; o2 += input7[2]*c7s; o3 += input7[3]*c7s; ) \
    output[0] = o0; output[1] = o1; output[2] = o2; output[3] = o3; \
    output += 4; input0 += 4; \
    IF1( input1 += 4; ) IF2( input2 += 4; ) IF3( input3 += 4; ) IF4( input4 += 4; ) \
    IF5( input5 += 4; ) IF6( input6 += 4; ) IF7( input7 += 4; ) \
  } \
  STBIR_NO_UNROLL_LOOP_START \
  while ( input0 < input0_end ) \
  { \
    float o0; \
    STBIR_NO_UNROLL(output); \
    STEP0_1() \
    IF1( o0 += input1[0] * c1s; ) \
    IF2( o0 += input2[0] * c2s; ) \
    IF3( o0 += input3[0] * c3s; ) \
    IF4( o0 += input4[0] * c4s; ) \
    IF5( o0 += input5[0] * c5s; ) \
    IF6( o0 += input6[0] * c6s; ) \
    IF7( o0 += input7[0] * c7s; ) \
    output[0] = o0; \
    ++output; ++input0; \
    IF1( ++input1; ) IF2( ++input2; ) IF3( ++input3; ) IF4( ++input4; ) \
    IF5( ++input5; ) IF6( ++input6; ) IF7( ++input7; ) \
  } \
}

#endif // STBIR_SIMD

STBIR__DEF_VERTICAL_GATHER( stbir__vg_1,      STBIR__VG_FIRST_X, STBIR__VG_FIRST_4, STBIR__VG_FIRST_1, STBIR__DO,   STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_1_cont, STBIR__VG_CONT_X,  STBIR__VG_CONT_4,  STBIR__VG_CONT_1,  STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_2,      STBIR__VG_FIRST_X, STBIR__VG_FIRST_4, STBIR__VG_FIRST_1, STBIR__SKIP, STBIR__DO,   STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_2_cont, STBIR__VG_CONT_X,  STBIR__VG_CONT_4,  STBIR__VG_CONT_1,  STBIR__SKIP, STBIR__DO,   STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_3,      STBIR__VG_FIRST_X, STBIR__VG_FIRST_4, STBIR__VG_FIRST_1, STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_3_cont, STBIR__VG_CONT_X,  STBIR__VG_CONT_4,  STBIR__VG_CONT_1,  STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_4,      STBIR__VG_FIRST_X, STBIR__VG_FIRST_4, STBIR__VG_FIRST_1, STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_4_cont, STBIR__VG_CONT_X,  STBIR__VG_CONT_4,  STBIR__VG_CONT_1,  STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__SKIP, STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_5,      STBIR__VG_FIRST_X, STBIR__VG_FIRST_4, STBIR__VG_FIRST_1, STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_5_cont, STBIR__VG_CONT_X,  STBIR__VG_CONT_4,  STBIR__VG_CONT_1,  STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__SKIP, STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_6,      STBIR__VG_FIRST_X, STBIR__VG_FIRST_4, STBIR__VG_FIRST_1, STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_6_cont, STBIR__VG_CONT_X,  STBIR__VG_CONT_4,  STBIR__VG_CONT_1,  STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__SKIP, STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_7,      STBIR__VG_FIRST_X, STBIR__VG_FIRST_4, STBIR__VG_FIRST_1, STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_7_cont, STBIR__VG_CONT_X,  STBIR__VG_CONT_4,  STBIR__VG_CONT_1,  STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__SKIP )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_8,      STBIR__VG_FIRST_X, STBIR__VG_FIRST_4, STBIR__VG_FIRST_1, STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO   )
STBIR__DEF_VERTICAL_GATHER( stbir__vg_8_cont, STBIR__VG_CONT_X,  STBIR__VG_CONT_4,  STBIR__VG_CONT_1,  STBIR__SKIP, STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO,   STBIR__DO   )

typedef void STBIR_VERTICAL_GATHERFUNC( float * output, float const * coeffs, float const ** inputs, float const * input0_end );

static STBIR_VERTICAL_GATHERFUNC * const stbir__vertical_gathers[8] = {
  stbir__vg_1, stbir__vg_2, stbir__vg_3, stbir__vg_4,
  stbir__vg_5, stbir__vg_6, stbir__vg_7, stbir__vg_8
};

static STBIR_VERTICAL_GATHERFUNC * const stbir__vertical_gathers_continues[8] = {
  stbir__vg_1_cont, stbir__vg_2_cont, stbir__vg_3_cont, stbir__vg_4_cont,
  stbir__vg_5_cont, stbir__vg_6_cont, stbir__vg_7_cont, stbir__vg_8_cont
};

// =========================================================================
// Ring buffer & gather loops
// =========================================================================

static float * stbir__get_ring_buffer_entry( stbir__info const * stbir_info, stbir__per_split_info const * split_info, int index )
{
  STBIR_ASSERT( index < stbir_info->ring_buffer_num_entries );
  #ifdef STBIR__SEPARATE_ALLOCATIONS
    return split_info->ring_buffers[ index ];
  #else
    return (float*) ( ( (char*) split_info->ring_buffer ) + ( (size_t) index * stbir_info->ring_buffer_length_bytes ) );
  #endif
}

static float * stbir__get_ring_buffer_scanline( stbir__info const * stbir_info, stbir__per_split_info const * split_info, int get_scanline )
{
  int ring_buffer_index = ( split_info->ring_buffer_begin_index + ( get_scanline - split_info->ring_buffer_first_scanline ) ) % stbir_info->ring_buffer_num_entries;
  return stbir__get_ring_buffer_entry( stbir_info, split_info, ring_buffer_index );
}

static void stbir__resample_horizontal_gather( stbir__info const * stbir_info, float * output_buffer, float const * input_buffer, stbir__column_slice const * slice )
{
  stbir__sampler const * horizontal = &stbir_info->horizontal;
  int prologue = horizontal->shared_prologue;
  int period = horizontal->shared_period;
  int epilogue_start = horizontal->num_contributors - horizontal->shared_epilogue;
  int x = slice->x0, x_end = slice->x0 + slice->width;
  int n0 = slice->first_n0;

  while ( x < x_end )
  {
    float const * decode = input_buffer + (ptrdiff_t)( n0 - slice->in_n0 ) * STBIR__CHANNELS;
    int run_end = x_end;
    int entry_stride = horizontal->entry_floats * (int) sizeof( float );

    if ( ( period ) && ( x < epilogue_start ) )
    {
      if ( period == 1 )
      {
        run_end = ( x < prologue ) ? prologue : epilogue_start;
        if ( x >= prologue )
          entry_stride = 0;
      }
      else
      {
        int pass = ( x < prologue ) ? 0 : ( ( x - prologue ) / period );
        run_end = prologue + ( pass + 1 ) * period;
        if ( run_end > epilogue_start )
          run_end = epilogue_start;
      }
      if ( run_end > x_end )
        run_end = x_end;
    }

    if ( ( entry_stride == 0 ) && ( stbir_info->horizontal_gather_period1 ) )
      stbir_info->horizontal_gather_period1( output_buffer, (unsigned int)( run_end - x ), decode, stbir__output_column_entry( horizontal, x ), 0 );
    else
      stbir_info->horizontal_gather_channels( output_buffer, (unsigned int)( run_end - x ), decode, stbir__output_column_entry( horizontal, x ), entry_stride );

    output_buffer += (ptrdiff_t)( run_end - x ) * STBIR__CHANNELS;

    if ( run_end == x_end )
      break;

    if ( run_end == epilogue_start )
      n0 = horizontal->shared_epilogue_n0;
    else if ( period )
      n0 = horizontal->shared_block_n0 + ( ( run_end - prologue ) / period ) * horizontal->shared_block_shift;
    x = run_end;
  }
}

static ptrdiff_t stbir__vertical_width_times_channels( stbir__info const * stbir_info, stbir__column_slice const * slice )
{
  int width = ( stbir_info->vertical_first ) ? ( slice->in_n1 - slice->in_n0 + 1 ) : slice->width;
  return (ptrdiff_t)STBIR__CHANNELS * width;
}

static void stbir__resample_vertical_gather( stbir__info const * stbir_info, stbir__per_split_info * split_info, int n, int contrib_n0, int contrib_n1, float const * vertical_coefficients, stbir__column_slice const * slice )
{
  float * encode_buffer = split_info->vertical_buffer;
  float * decode_buffer = split_info->decode_buffer;
  int vertical_first = stbir_info->vertical_first;
  ptrdiff_t width_times_channels = stbir__vertical_width_times_channels( stbir_info, slice );
  int k = 0, total = contrib_n1 - contrib_n0 + 1;

  STBIR_ASSERT( total > 0 );
  do {
    float const * inputs[8];
    int i, cnt = total;
    if ( cnt > 8 )
      cnt = 8;
    for ( i = 0 ; i < cnt ; i++ )
      inputs[ i ] = stbir__get_ring_buffer_scanline( stbir_info, split_info, k + i + contrib_n0 );

    {
      STBIR_VERTICAL_GATHERFUNC * fn = ( k == 0 )
        ? stbir__vertical_gathers[ cnt - 1 ]
        : stbir__vertical_gathers_continues[ cnt - 1 ];
      fn( ( vertical_first ) ? decode_buffer : encode_buffer,
        vertical_coefficients + k, inputs, inputs[0] + width_times_channels );
    }
    k += cnt;
    total -= cnt;
  } while ( total );

  if ( vertical_first )
  {
    decode_buffer[ width_times_channels ] = 0.0f;
    decode_buffer[ width_times_channels + 1 ] = 0.0f;
    stbir__resample_horizontal_gather( stbir_info, encode_buffer, decode_buffer, slice );
  }

  stbir__encode_scanline( stbir_info, encode_buffer, n, slice );
}

static void stbir__decode_and_resample_for_vertical_gather_loop( stbir__info const * stbir_info, stbir__per_split_info * split_info, int n, stbir__column_slice const * slice )
{
  int ring_buffer_index;
  float * ring_buffer;

  stbir__decode_scanline( stbir_info, n, split_info->decode_buffer, slice );
  split_info->ring_buffer_last_scanline = n;

  ring_buffer_index = ( split_info->ring_buffer_begin_index + ( split_info->ring_buffer_last_scanline - split_info->ring_buffer_first_scanline ) ) % stbir_info->ring_buffer_num_entries;
  ring_buffer = stbir__get_ring_buffer_entry( stbir_info, split_info, ring_buffer_index );

  stbir__resample_horizontal_gather( stbir_info, ring_buffer, split_info->decode_buffer, slice );
}

static int stbir__lowest_scanline_needed( stbir__sampler const * vertical, int y, int max_look )
{
  int start_n0, lowest_n0, n0, n1, j;

  stbir__output_range( vertical, y, &start_n0, &n1 );
  lowest_n0 = start_n0;
  for (j = 1; j <= max_look; j++)
  {
    stbir__output_range( vertical, y + j, &n0, &n1 );
    if ( n0 > start_n0 )
      break;
    if ( n0 < lowest_n0 )
      lowest_n0 = n0;
  }
  return lowest_n0;
}

static void stbir__vertical_gather_loop( stbir__info const * stbir_info, stbir__per_split_info * split_info, stbir__column_slice const * slice )
{
  stbir__sampler const * vertical = &stbir_info->vertical;
  int y, end_output_y = vertical->scale_info.output_sub_size;

  {
    int look = vertical->filter_pixel_margin * 3;
    if ( look > ( end_output_y - 1 ) )
      look = end_output_y - 1;
    split_info->ring_buffer_begin_index = 0;
    split_info->ring_buffer_first_scanline = stbir__lowest_scanline_needed( vertical, 0, look );
    split_info->ring_buffer_last_scanline = split_info->ring_buffer_first_scanline - 1;
  }

  for (y = 0; y < end_output_y; y++)
  {
    int in_first_scanline, in_last_scanline;
    float const * vertical_coefficients = stbir__output_coefficients( vertical, y );

    stbir__output_range( vertical, y, &in_first_scanline, &in_last_scanline );

    while ( ( in_first_scanline < in_last_scanline ) && ( vertical_coefficients[0] == 0.0f ) )
    {
      ++in_first_scanline;
      ++vertical_coefficients;
    }
    while ( ( in_last_scanline > in_first_scanline ) && ( vertical_coefficients[ in_last_scanline - in_first_scanline ] == 0.0f ) )
      --in_last_scanline;

    STBIR_ASSERT( in_first_scanline >= split_info->ring_buffer_first_scanline );

    while ( in_last_scanline > split_info->ring_buffer_last_scanline )
    {
      STBIR_ASSERT( ( split_info->ring_buffer_last_scanline - split_info->ring_buffer_first_scanline + 1 ) <= stbir_info->ring_buffer_num_entries );

      if ( ( split_info->ring_buffer_last_scanline - split_info->ring_buffer_first_scanline + 1 ) == stbir_info->ring_buffer_num_entries )
      {
        split_info->ring_buffer_first_scanline++;
        split_info->ring_buffer_begin_index++;
      }

      if ( stbir_info->vertical_first )
      {
        float * ring_buffer = stbir__get_ring_buffer_scanline( stbir_info, split_info, ++split_info->ring_buffer_last_scanline );
        stbir__decode_scanline( stbir_info, split_info->ring_buffer_last_scanline, ring_buffer, slice );
      }
      else
      {
        stbir__decode_and_resample_for_vertical_gather_loop( stbir_info, split_info, split_info->ring_buffer_last_scanline + 1, slice );
      }
    }

    stbir__resample_vertical_gather( stbir_info, split_info, y, in_first_scanline, in_last_scanline, vertical_coefficients, slice );
  }
}

// =========================================================================
// Sampler setup, L2 cache column slicing, memory allocation & execution
// =========================================================================

static int stbir__set_sampler( stbir__sampler * samp, stbir__scale_info const * scale_info, int always_gather )
{
  samp->scale_info = *scale_info;
  samp->filter_pixel_width = stbir__get_filter_pixel_width( scale_info );
  if ( ( !always_gather ) && ( samp->filter_pixel_width > STBIR_FORCE_GATHER_FILTER_SCANLINES_AMOUNT ) )
    return 0; // vertical scatter path is intentionally omitted

  samp->coefficient_width = stbir__get_coefficient_width( samp );
  samp->filter_pixel_margin = samp->filter_pixel_width / 2;
  samp->num_contributors = scale_info->output_sub_size;

  samp->entry_floats = 0;
  samp->shared_period = 0;
  samp->shared_prologue = 0;
  samp->shared_epilogue = 0;
  samp->shared_block_n0 = 0;
  samp->shared_block_shift = 0;
  samp->shared_epilogue_n0 = 0;
  samp->contributors_size = (size_t)samp->num_contributors * sizeof(stbir__contributors);
  samp->coefficients_size = (size_t)samp->num_contributors * STBIR__COLUMN_ENTRY_FLOATS( samp->coefficient_width ) * sizeof(float) + sizeof(float)*STBIR_INPUT_CALLBACK_PADDING;
  return 1;
}

static int stbir__last_contributing_input( int start, int end, int step, int fallback, stbir_real support, stbir__scale_info const * scale_info )
{
  int n = start;
  int last = fallback;
  int seen = 0;

  while ( ( step < 0 ) ? ( n >= end ) : ( n <= end ) )
  {
    int out_first_pixel, out_last_pixel;
    stbir__input_out_pixel_range( scale_info, n, support, &out_first_pixel, &out_last_pixel );
    if ( out_first_pixel > out_last_pixel )
    {
      if ( seen )
        break;
    }
    else
    {
      last = n;
      seen = 1;
    }
    n += step;
  }
  return last;
}

static void stbir__get_conservative_extents( stbir__sampler const * samp, stbir__contributors * range )
{
  stbir_real in_pixels_radius = stbir__filter_radius_in_input_pixels( &samp->scale_info );
  int input_full_size = samp->scale_info.input_full_size;
  stbir_real inv_scale = samp->scale_info.inv_scale;
  stbir_real filter_support = in_pixels_radius / inv_scale;
  int filter_pixel_margin = samp->filter_pixel_margin;
  int output_sub_size = samp->scale_info.output_sub_size;
  int in_first_pixel, in_last_pixel;

  stbir__calculate_in_pixel_range( &in_first_pixel, &in_last_pixel, (stbir_real)0.0, (stbir_real)0.0, inv_scale );
  range->n0 = in_first_pixel;
  stbir__calculate_in_pixel_range( &in_first_pixel, &in_last_pixel, (stbir_real)output_sub_size, (stbir_real)0.0, inv_scale );
  range->n1 = in_last_pixel;

  range->n0 = stbir__last_contributing_input( range->n0 + 1, -filter_pixel_margin, -1, range->n0, filter_support, &samp->scale_info );
  range->n1 = stbir__last_contributing_input( range->n1 - 1, input_full_size + filter_pixel_margin - 1, 1, range->n1, filter_support, &samp->scale_info );

  if ( (int)samp->scale_info.scale_numerator < output_sub_size )
    range->n1 += 1;

  if ( range->n0 < 0 )
    range->n0 = 0;
  if ( range->n1 >= input_full_size )
    range->n1 = input_full_size - 1;
}

static void stbir__free_internal_mem( stbir__info * info )
{
  #define STBIR__FREE_AND_CLEAR( ptr ) do { if ( ptr ) { void * p = (ptr); (ptr) = 0; STBIR_FREE( p, info->user_data ); } } while (0)

  if ( info )
  {
  #ifndef STBIR__SEPARATE_ALLOCATIONS
    STBIR__FREE_AND_CLEAR( info->alloced_mem );
  #else
    int j;
    if ( info->split.ring_buffers )
    {
      for ( j = 0 ; j < info->alloc_ring_buffer_num_entries ; j++ )
      {
        float * ring_buffer = info->split.ring_buffers[j];
        if ( ring_buffer )
        {
          #ifdef STBIR_SIMD8
          --ring_buffer;
          #endif
          STBIR_FREE( ring_buffer, info->user_data );
        }
      }
      STBIR__FREE_AND_CLEAR( info->split.ring_buffers );
    }
    if ( info->split.decode_buffer_alloc )
    {
      #ifdef STBIR_SIMD8
      info->split.decode_buffer_alloc = ( (float*)info->split.decode_buffer_alloc ) - 1;
      #endif
      STBIR__FREE_AND_CLEAR( info->split.decode_buffer_alloc );
    }
    STBIR__FREE_AND_CLEAR( info->split.vertical_buffer_alloc );
    STBIR__FREE_AND_CLEAR( info->column_slices );
    if ( info->vertical.contributors != info->horizontal.contributors )
    {
      STBIR__FREE_AND_CLEAR( info->vertical.coefficients );
      STBIR__FREE_AND_CLEAR( info->vertical.contributors );
    }
    STBIR__FREE_AND_CLEAR( info->horizontal.coefficients );
    STBIR__FREE_AND_CLEAR( info->horizontal.contributors );
    STBIR__FREE_AND_CLEAR( info->alloced_mem );
    STBIR_FREE( info, info->user_data );
  #endif
  }

  #undef STBIR__FREE_AND_CLEAR
}

static int stbir__horizontal_cost_bucket( int taps )
{
  if ( taps <= 4 ) return ( taps < 1 ) ? 0 : taps - 1;
  if ( taps <= 6 ) return 4;
  if ( taps <= 8 ) return 5;
  if ( taps <= 12 ) return 6;
  if ( taps <= 17 ) return 7;
  return 8;
}

// 3-channel (STBIR_RGB) horizontal kernel cost rows from upstream v2.50
static const float stbir__horizontal_cost_3ch[9] = {
  5.495f, 3.718f, 3.206f, 7.861f, 4.816f, 5.584f, 5.741f, 5.584f, 6.068f
};

static const float stbir__horizontal_cost_period1_3ch[9] = {
  5.024f, 3.033f, 3.583f, 3.683f, 3.268f, 4.432f, 3.650f, 4.231f, 5.283f
};

static void stbir__mul_64x64( stbir_int64 a, stbir_int64 b, stbir_int64 * hi, stbir_uint64 * lo )
{
  stbir_uint64 ua = (stbir_uint64) a, ub = (stbir_uint64) b;
  stbir_uint64 a0 = ua & 0xffffffffu, a1 = ua >> 32, b0 = ub & 0xffffffffu, b1 = ub >> 32;
  stbir_uint64 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
  stbir_uint64 mid = ( p00 >> 32 ) + ( p01 & 0xffffffffu ) + ( p10 & 0xffffffffu );
  stbir_uint64 uhi = p11 + ( p01 >> 32 ) + ( p10 >> 32 ) + ( mid >> 32 );
  *lo = ( mid << 32 ) | ( p00 & 0xffffffffu );
  if ( a < 0 ) uhi -= ub;
  if ( b < 0 ) uhi -= ua;
  *hi = (stbir_int64) uhi;
}

static int stbir__products_le( stbir_int64 a, stbir_int64 b, stbir_int64 c, stbir_int64 d )
{
  stbir_int64 lhi, rhi;
  stbir_uint64 llo, rlo;
  stbir__mul_64x64( a, b, &lhi, &llo );
  stbir__mul_64x64( c, d, &rhi, &rlo );
  return ( lhi < rhi ) || ( ( lhi == rhi ) && ( llo <= rlo ) );
}

static int stbir__should_do_vertical_first( int horizontal_filter_pixel_width, int horizontal_input_size, int horizontal_output_size, int horizontal_is_period1,
                                            int vertical_filter_pixel_width, int vertical_input_size, int vertical_output_size )
{
  int bucket = stbir__horizontal_cost_bucket( horizontal_filter_pixel_width );
  stbir_int64 cost_ratio = (stbir_int64) ( ( horizontal_is_period1 ? stbir__horizontal_cost_period1_3ch : stbir__horizontal_cost_3ch )[ bucket ] * 1000.0f + 0.5f );
  stbir_int64 horizontal_input = horizontal_input_size;
  stbir_int64 vertical_input = vertical_input_size;
  stbir_int64 horizontal_output = horizontal_output_size;
  stbir_int64 vertical_output = vertical_output_size;
  stbir_int64 vertical_taps = (stbir_int64) vertical_filter_pixel_width + 1;

  return stbir__products_le( vertical_taps * vertical_output, ( horizontal_input - horizontal_output ) * 1000,
                             cost_ratio * ( horizontal_input + horizontal_output ), vertical_input - vertical_output );
}

#if defined(__x86_64__) || defined(__i386__)
  #define STBIR__L2_FROM_CPUID
  #include <cpuid.h>
#endif

static int stbir__l2_cache_size( void )
{
  int bytes = 0;

  #ifdef STBIR__L2_FROM_CPUID
  {
    unsigned int regs[4] = { 0, 0, 0, 0 };
    if ( __get_cpuid_max( 0x80000000u, 0 ) >= 0x80000006u )
    {
      __get_cpuid( 0x80000006u, &regs[0], &regs[1], &regs[2], &regs[3] );
      bytes = (int) ( regs[2] >> 16 ) * 1024;
    }
  }
  #endif

  if ( bytes <= 0 )
    bytes = 256 * 1024;
  else if ( bytes >= 1024 * 1024 )
    bytes = 512 * 1024;

  return bytes;
}

#define STBIR__SLICE_STEP 16

static int stbir__slice_max_count( int output_columns )
{
  int n = output_columns / STBIR__SLICE_STEP;
  return ( n < 1 ) ? 1 : n;
}

static int stbir__slice_end( int output_columns, int num_slices, int slice )
{
  stbir_uint64 end;
  if ( slice >= num_slices - 1 )
    return output_columns;
  end = ( (stbir_uint64)( slice + 1 ) * (stbir_uint64)output_columns ) / (stbir_uint64)num_slices;
  return ( (int)end / STBIR__SLICE_STEP ) * STBIR__SLICE_STEP;
}

static int stbir__slice_columns_for( int output_columns, int slices )
{
  int columns = ( output_columns + slices - 1 ) / slices + STBIR__SLICE_STEP;
  if ( columns >= output_columns )
    columns = output_columns;
  return columns;
}

static int stbir__slice_in_span_for( stbir__sampler const * horizontal, int slice_columns, int conservative_in_span )
{
  int span = (int)( slice_columns * horizontal->scale_info.inv_scale ) + 1 + horizontal->filter_pixel_width + 2 * horizontal->coefficient_width + 4;
  if ( ( slice_columns >= horizontal->scale_info.output_sub_size ) || ( span > conservative_in_span ) )
    span = conservative_in_span;
  return span;
}

static size_t stbir__ring_bytes_for( stbir__sampler const * horizontal, int slice_columns, int conservative_in_span, int vertical_first, int ring_entries )
{
  int row_pixels = vertical_first ? stbir__slice_in_span_for( horizontal, slice_columns, conservative_in_span ) : slice_columns;
  return (size_t)ring_entries * ( (size_t)row_pixels * STBIR__CHANNELS * sizeof(float) + sizeof(float)*STBIR_INPUT_CALLBACK_PADDING );
}

static int stbir__choose_column_slices( stbir__sampler const * horizontal, int conservative_in_span, int vertical_first, int ring_entries )
{
  int output_columns = horizontal->scale_info.output_sub_size;
  size_t budget = (size_t)stbir__l2_cache_size();
  size_t allowed = budget + budget / 8;
  int max_slices = stbir__slice_max_count( output_columns );
  int slices;

  for (slices = 1; slices < max_slices; slices++)
  {
    int slice_columns = stbir__slice_columns_for( output_columns, slices );
    if ( stbir__ring_bytes_for( horizontal, slice_columns, conservative_in_span, vertical_first, ring_entries ) <= allowed )
      return slices;
  }
  return max_slices;
}

static void stbir__build_column_slices( stbir__info * info, int slice_columns, int in_span_bound )
{
  stbir__sampler const * horizontal = &info->horizontal;
  int output_columns = horizontal->scale_info.output_sub_size;
  int widest = horizontal->coefficient_width;
  int first_column, end_column;
  int slice_index = 0;

  STBIR__UNUSED( in_span_bound );
  STBIR__UNUSED( slice_columns );

  for (first_column = 0; first_column < output_columns; first_column = end_column, slice_index++)
  {
    stbir__column_slice * slice = info->column_slices + slice_index;
    int in_first = 0x7fffffff;
    int in_last = -0x7fffffff;
    int x, unused;

    end_column = stbir__slice_end( output_columns, info->num_column_slices, slice_index );
    STBIR_ASSERT( ( end_column > first_column ) && ( end_column <= output_columns ) && ( ( end_column - first_column ) <= slice_columns ) );

    for (x = first_column; x < end_column; x++)
    {
      stbir__contributors contributor;
      int last_read;
      stbir__output_range( horizontal, x, &contributor.n0, &contributor.n1 );
      last_read = contributor.n0 + stbir__horizontal_read_extent( &contributor, widest ) - 1;
      if ( contributor.n0 < in_first )
        in_first = contributor.n0;
      if ( last_read > in_last )
        in_last = last_read;
    }

    STBIR_ASSERT( in_first >= info->conservative_extents.n0 );
    STBIR_ASSERT( in_last <= info->conservative_extents.n1 );
    STBIR_ASSERT( ( in_last - in_first + 1 ) <= in_span_bound );

    slice->x0 = first_column;
    slice->width = end_column - first_column;
    slice->in_n0 = in_first;
    slice->in_n1 = in_last;
    stbir__output_range( horizontal, first_column, &slice->first_n0, &unused );
  }

  STBIR_ASSERT( slice_index == info->num_column_slices );
}

#define STBIR__4K_ALIAS_SKEW_SLACK 4096

static int stbir__samplers_match( stbir__sampler const * horizontal, stbir__sampler const * vertical )
{
  return ( horizontal->scale_info.input_full_size == vertical->scale_info.input_full_size ) &&
         ( horizontal->scale_info.output_sub_size == vertical->scale_info.output_sub_size );
}

static void stbir__select_horizontal_kernels( stbir__info * info, stbir__sampler const * horizontal )
{
  int widest = horizontal->extent_info.widest;
  info->horizontal_gather_channels = stbir__hg_n_coeffs_funcs[ widest & 3 ];
  if ( widest <= 17 )
    info->horizontal_gather_channels = stbir__hg_funcs[ widest - 1 ];

  info->horizontal_gather_period1 = 0;
  if ( ( horizontal->shared_period == 1 ) && ( widest <= 17 ) )
    info->horizontal_gather_period1 = stbir__hg_period1_funcs[ widest ];
}

typedef struct
{
  int num_column_slices;
  int slice_columns;
  int slice_in_span;
  size_t decode_buffer_size;
  size_t ring_buffer_length_bytes;
  size_t ring_buffer_size;
  size_t vertical_buffer_size;
} stbir__slice_buffer_sizes;

static void stbir__size_slice_buffers( stbir__slice_buffer_sizes * sizes, stbir__sampler const * horizontal, int conservative_in_span, int l2_slices, int vertical_first, int ring_buffer_num_entries )
{
  int output_columns = horizontal->scale_info.output_sub_size;
  int max_slices = stbir__slice_max_count( output_columns );

  sizes->num_column_slices = ( l2_slices > max_slices ) ? max_slices : l2_slices;
  sizes->slice_columns = stbir__slice_columns_for( output_columns, sizes->num_column_slices );
  sizes->slice_in_span = stbir__slice_in_span_for( horizontal, sizes->slice_columns, conservative_in_span );

  sizes->decode_buffer_size = (size_t)sizes->slice_in_span * STBIR__CHANNELS * sizeof(float) + sizeof(float)*STBIR_INPUT_CALLBACK_PADDING;
#if defined( STBIR__SEPARATE_ALLOCATIONS ) && defined(STBIR_SIMD8)
  sizes->decode_buffer_size += sizeof(float);
#endif

  sizes->ring_buffer_length_bytes = (size_t)sizes->slice_columns * STBIR__CHANNELS * sizeof(float) + sizeof(float)*STBIR_INPUT_CALLBACK_PADDING;
  if ( vertical_first )
    sizes->ring_buffer_length_bytes = ( sizes->decode_buffer_size + 15 ) & ~(size_t)15;

  if ( ( sizes->ring_buffer_length_bytes & 4095 ) == 0 )
    sizes->ring_buffer_length_bytes += 64 * 3;

  sizes->ring_buffer_size = (size_t)ring_buffer_num_entries * sizes->ring_buffer_length_bytes;
  sizes->vertical_buffer_size = (size_t)sizes->slice_columns * STBIR__CHANNELS * sizeof(float) + sizeof(float);
}

static stbir__info * stbir__alloc_internal_mem_and_build_samplers( stbir__sampler * horizontal, stbir__sampler * vertical, stbir__contributors const * conservative, void * user_data )
{
  stbir__info * info = 0;
  void * alloced = 0;
  int vertical_first;
  int alloc_ring_buffer_num_entries;
  int conservative_in_span, l2_slices;
  int copy_horizontal;
  stbir__slice_buffer_sizes sizes;

  stbir__plan_polyphase_sharing( horizontal, 1 );
  stbir__plan_polyphase_sharing( vertical, 0 );

  vertical_first = stbir__should_do_vertical_first(
    horizontal->filter_pixel_width, horizontal->scale_info.input_full_size, horizontal->scale_info.output_sub_size, horizontal->shared_period == 1,
    vertical->filter_pixel_width, vertical->scale_info.input_full_size, vertical->scale_info.output_sub_size );

  alloc_ring_buffer_num_entries = vertical->filter_pixel_width + 1;
  conservative_in_span = conservative->n1 - conservative->n0 + 1;
  l2_slices = stbir__choose_column_slices( horizontal, conservative_in_span, vertical_first, alloc_ring_buffer_num_entries );

  stbir__size_slice_buffers( &sizes, horizontal, conservative_in_span, l2_slices, vertical_first, alloc_ring_buffer_num_entries );
  copy_horizontal = stbir__samplers_match( horizontal, vertical );

  for(;;)
  {
    void * advance_mem = alloced;

#ifdef STBIR__SEPARATE_ALLOCATIONS
    #define STBIR__NEXT_PTR( ptr, size, ntype ) if ( alloced ) { void * p = STBIR_MALLOC( size, user_data ); if ( p == 0 ) { if ( info ) stbir__free_internal_mem( info ); else STBIR_FREE( alloced, user_data ); return 0; } (ptr) = (ntype*)p; }
#else
    #define STBIR__NEXT_PTR( ptr, size, ntype ) advance_mem = (void*) ( ( ((size_t)advance_mem) + 15 ) & ~(size_t)15 ); if ( alloced ) ptr = (ntype*)advance_mem; advance_mem = (char*)(((size_t)advance_mem) + (size));
#endif

    STBIR__NEXT_PTR( info, sizeof( stbir__info ), stbir__info );
    if ( info )
    {
      info->alloced_mem = alloced;
      info->user_data = user_data;
      info->alloc_ring_buffer_num_entries = alloc_ring_buffer_num_entries;
      info->ring_buffer_num_entries = 0;
      info->ring_buffer_length_bytes = sizes.ring_buffer_length_bytes;
      info->vertical_first = vertical_first;
      info->column_slices = 0;
      info->horizontal.contributors = 0;
      info->horizontal.coefficients = 0;
      info->vertical.contributors = 0;
      info->vertical.coefficients = 0;
      #ifdef STBIR__SEPARATE_ALLOCATIONS
      info->split.ring_buffers = 0;
      info->split.decode_buffer_alloc = 0;
      info->split.vertical_buffer_alloc = 0;
      #endif
    }

    STBIR__NEXT_PTR( info->split.decode_buffer, sizes.decode_buffer_size + STBIR__4K_ALIAS_SKEW_SLACK, float );
#ifdef STBIR__SEPARATE_ALLOCATIONS
    #ifdef STBIR_SIMD8
    if ( info )
      ++info->split.decode_buffer;
    #endif
    if ( info )
      info->split.decode_buffer_alloc = info->split.decode_buffer;

    STBIR__NEXT_PTR( info->split.ring_buffers, (size_t)alloc_ring_buffer_num_entries * sizeof(float*), float* );
    {
      int j;
      if ( info )
      {
        for ( j = 0 ; j < alloc_ring_buffer_num_entries ; j++ )
          info->split.ring_buffers[j] = 0;
      }
      for ( j = 0 ; j < alloc_ring_buffer_num_entries ; j++ )
      {
        STBIR__NEXT_PTR( info->split.ring_buffers[j], sizes.ring_buffer_length_bytes, float );
        #ifdef STBIR_SIMD8
        if ( info )
          ++info->split.ring_buffers[j];
        #endif
      }
    }
#else
    STBIR__NEXT_PTR( info->split.ring_buffer, sizes.ring_buffer_size + STBIR__4K_ALIAS_SKEW_SLACK, float );
#endif
    STBIR__NEXT_PTR( info->split.vertical_buffer, sizes.vertical_buffer_size + STBIR__4K_ALIAS_SKEW_SLACK, float );

    if ( info )
    {
      #ifndef STBIR__SEPARATE_ALLOCATIONS
      info->split.decode_buffer_alloc = info->split.decode_buffer;
      info->split.ring_buffer_alloc = info->split.ring_buffer;
      #endif
      info->split.vertical_buffer_alloc = info->split.vertical_buffer;
    }

    STBIR__NEXT_PTR( info->horizontal.contributors, horizontal->contributors_size, stbir__contributors );
    STBIR__NEXT_PTR( info->horizontal.coefficients, horizontal->coefficients_size, float );

    if ( !copy_horizontal )
    {
      STBIR__NEXT_PTR( info->vertical.contributors, vertical->contributors_size, stbir__contributors );
      STBIR__NEXT_PTR( info->vertical.coefficients, vertical->coefficients_size, float );
    }

    if ( info )
    {
      horizontal->contributors = info->horizontal.contributors;
      horizontal->coefficients = info->horizontal.coefficients;
      vertical->contributors = info->vertical.contributors;
      vertical->coefficients = info->vertical.coefficients;
    }

    STBIR__NEXT_PTR( info->column_slices, sizeof( stbir__column_slice ) * (size_t)sizes.num_column_slices, stbir__column_slice );

    if ( info )
    {
      stbir__calculate_filters( horizontal );
      stbir__select_horizontal_kernels( info, horizontal );

      info->conservative_extents = *conservative;

      if ( horizontal->shared_period )
        horizontal->coefficient_width = stbir__pack_shared_coefficients( horizontal, info->conservative_extents.n0, info->conservative_extents.n1 );
      else
        horizontal->coefficient_width = stbir__pack_coefficients( horizontal->num_contributors, horizontal->contributors, horizontal->coefficients, horizontal->coefficient_width, horizontal->extent_info.widest, info->conservative_extents.n0, info->conservative_extents.n1 );
      horizontal->entry_floats = STBIR__COLUMN_ENTRY_FLOATS( horizontal->coefficient_width );

      STBIR_MEMCPY( &info->horizontal, horizontal, sizeof( stbir__sampler ) );

      info->num_column_slices = sizes.num_column_slices;
      stbir__build_column_slices( info, sizes.slice_columns, sizes.slice_in_span );

      if ( copy_horizontal )
      {
        STBIR_MEMCPY( vertical, horizontal, sizeof( stbir__sampler ) );
        vertical->coefficients += 2;
        vertical->coefficient_width = horizontal->entry_floats;
      }
      else
      {
        stbir__calculate_filters( vertical );
      }
      STBIR_MEMCPY( &info->vertical, vertical, sizeof( stbir__sampler ) );

      if ( !stbir__fill_column_entries( &info->horizontal ) )
      {
        stbir__free_internal_mem( info );
        return 0;
      }

      info->ring_buffer_num_entries = info->vertical.extent_info.widest;
      STBIR_ASSERT( info->ring_buffer_num_entries <= info->alloc_ring_buffer_num_entries );
      return info;
    }
    #undef STBIR__NEXT_PTR

    alloced = STBIR_MALLOC( 15 + (size_t)advance_mem, user_data );
    if ( alloced == 0 )
      return 0;
  }
}

static size_t stbir__4K_alias_place( void * alloc, size_t want )
{
  size_t have = ( (size_t)alloc ) & 4095;
  return ( ( want - have ) & 4095 ) & ~(size_t)15;
}

static void stbir__4K_alias_skew_buffers( stbir__info * info )
{
  stbir__per_split_info * split_info = &info->split;
  size_t first = ( ( (size_t)info->input_data ) + 2048 ) & 4095;
  size_t second = ( first + 2048 ) & 4095;

  if ( info->vertical_first )
  {
    #ifndef STBIR__SEPARATE_ALLOCATIONS
    split_info->ring_buffer = (float*) ( (char*)split_info->ring_buffer_alloc + stbir__4K_alias_place( split_info->ring_buffer_alloc, first ) );
    #endif
    split_info->decode_buffer = (float*) ( (char*)split_info->decode_buffer_alloc + stbir__4K_alias_place( split_info->decode_buffer_alloc, second ) );
    split_info->vertical_buffer = (float*) ( (char*)split_info->vertical_buffer_alloc + stbir__4K_alias_place( split_info->vertical_buffer_alloc, ( second + 2048 ) & 4095 ) );
  }
  else
  {
    split_info->decode_buffer = (float*) ( (char*)split_info->decode_buffer_alloc + stbir__4K_alias_place( split_info->decode_buffer_alloc, first ) );
    #ifndef STBIR__SEPARATE_ALLOCATIONS
    split_info->ring_buffer = (float*) ( (char*)split_info->ring_buffer_alloc + stbir__4K_alias_place( split_info->ring_buffer_alloc, second ) );
    #endif
    split_info->vertical_buffer = (float*) ( (char*)split_info->vertical_buffer_alloc + stbir__4K_alias_place( split_info->vertical_buffer_alloc, first ) );
  }
}

static stbir_uint64 stbir__gcd( stbir_uint64 a, stbir_uint64 b )
{
  while ( b )
  {
    stbir_uint64 remainder = a % b;
    a = b;
    b = remainder;
  }
  return a;
}

static void stbir__calculate_scale_info( stbir__scale_info * scale_info, int output_size, int input_size )
{
  stbir_uint64 numer = (stbir_uint64)output_size;
  stbir_uint64 denom = (stbir_uint64)input_size;
  stbir_uint64 g = stbir__gcd( numer, denom );

  numer /= g;
  denom /= g;

  scale_info->scale_numerator = (stbir_uint32)numer;
  scale_info->scale_denominator = (stbir_uint32)denom;
  scale_info->scale = (stbir_real)scale_info->scale_numerator / (stbir_real)scale_info->scale_denominator;
  scale_info->inv_scale = (stbir_real)scale_info->scale_denominator / (stbir_real)scale_info->scale_numerator;
  scale_info->tap_scale_out = (stbir_real)1.0 / ( (stbir_real)2.0 * (stbir_real)scale_info->scale_denominator );
  scale_info->input_full_size = input_size;
  scale_info->output_sub_size = output_size;
}

// =========================================================================
// Public API (trimmed to the 3 functions jpws calls)
// =========================================================================

STBIRDEF void stbir_resize_init( STBIR_RESIZE * resize,
                                 const void *input_pixels,  int input_w,  int input_h, stbir_int64 input_stride_in_bytes,
                                       void *output_pixels, int output_w, int output_h, stbir_int64 output_stride_in_bytes,
                                 stbir_pixel_layout pixel_layout, stbir_datatype data_type )
{
  resize->user_data = resize;
  resize->input_pixels = input_pixels;
  resize->input_w = input_w;
  resize->input_h = input_h;
  resize->output_pixels = output_pixels;
  resize->output_w = output_w;
  resize->output_h = output_h;
  resize->input_stride_in_bytes = input_stride_in_bytes;
  resize->output_stride_in_bytes = output_stride_in_bytes;
  resize->pixel_layout = pixel_layout;
  resize->data_type = data_type;
}

STBIRDEF void stbir_set_user_data( STBIR_RESIZE * resize, void * user_data )
{
  resize->user_data = user_data;
}

STBIRDEF int stbir_resize_extended( STBIR_RESIZE * resize )
{
  stbir__scale_info h_scale, v_scale;
  stbir__sampler horizontal, vertical;
  stbir__contributors conservative = { 0, 0 };
  stbir__info * info;
  stbir_int64 in_stride, out_stride;
  int b;

  if ( ( !resize ) || ( !resize->input_pixels ) || ( !resize->output_pixels ) )
    return 0;
  if ( ( resize->pixel_layout != STBIR_RGB ) || ( resize->data_type != STBIR_TYPE_UINT8_SRGB ) )
    return 0;
  if ( ( resize->input_w <= 0 ) || ( resize->input_h <= 0 ) ||
       ( resize->input_w > STBIR__MAX_DIMENSION ) || ( resize->input_h > STBIR__MAX_DIMENSION ) ||
       ( resize->output_w <= 0 ) || ( resize->output_h <= 0 ) ||
       ( resize->output_w >= resize->input_w ) || ( resize->output_h >= resize->input_h ) )
    return 0;

  in_stride = resize->input_stride_in_bytes ? resize->input_stride_in_bytes : (stbir_int64)resize->input_w * STBIR__CHANNELS;
  out_stride = resize->output_stride_in_bytes ? resize->output_stride_in_bytes : (stbir_int64)resize->output_w * STBIR__CHANNELS;

  stbir__calculate_scale_info( &h_scale, resize->output_w, resize->input_w );
  stbir__calculate_scale_info( &v_scale, resize->output_h, resize->input_h );

  if ( !stbir__set_sampler( &horizontal, &h_scale, 1 ) )
    return 0;
  stbir__get_conservative_extents( &horizontal, &conservative );
  if ( !stbir__set_sampler( &vertical, &v_scale, 0 ) )
    return 0;

  info = stbir__alloc_internal_mem_and_build_samplers( &horizontal, &vertical, &conservative, resize->user_data );
  if ( !info )
    return 0;

  info->input_data = resize->input_pixels;
  info->output_data = resize->output_pixels;
  info->input_stride_bytes = in_stride;
  info->output_stride_bytes = out_stride;

  stbir__4K_alias_skew_buffers( info );

  for ( b = 0 ; b < info->num_column_slices ; b++ )
    stbir__vertical_gather_loop( info, &info->split, info->column_slices + b );

  stbir__free_internal_mem( info );
  return 1;
}

#endif // STB_IMAGE_RESIZE_IMPLEMENTATION

/*
------------------------------------------------------------------------------
This software is available under 2 licenses -- choose whichever you prefer.
------------------------------------------------------------------------------
ALTERNATIVE A - MIT License
Copyright (c) 2017 Sean Barrett
Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:
The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.
THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
------------------------------------------------------------------------------
ALTERNATIVE B - Public Domain (www.unlicense.org)
This is free and unencumbered software released into the public domain.
Anyone is free to copy, modify, publish, use, compile, sell, or distribute this
software, either in source code form or as a compiled binary, for any purpose,
commercial or non-commercial, and by any means.
In jurisdictions that recognize copyright laws, the author or authors of this
software dedicate any and all copyright interest in the software to the public
domain. We make this dedication for the benefit of the software at large and to
the detriment of our heirs and successors. We intend this dedication for the
public domain. We make this dedication for the benefit of the public at large and
to the detriment of our heirs and successors. We intend this dedication to be an
overt act of relinquishment in perpetuity of all present and future rights to
this software under copyright law.
THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
------------------------------------------------------------------------------
*/
