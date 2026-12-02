/*
 * test_hdr_exposure.c
 *
 * Behavior coverage for the Radiance RGBE HDR float decoder and the
 * exposure scaling stage ordering in stb_image.h.
 *
 * The decode pipeline under test is deliberately split into ordered stages:
 *
 *   1. RGBE file exponent byte + mantissa bytes -> linear float radiance
 *      (canonical RGBE formula: C = (m + 0.5) * 2^(E - 136), E == 0 -> 0)
 *   2. exposure multiplier applied to the reconstructed float color channels
 *   3. normalization into the finite float output range
 *
 * This test covers:
 *   - positive and negative RGBE exponents (E above/below the 128 bias),
 *   - extremely bright (E = 255, mantissa = 255) and extremely dark
 *     (E = 1, mantissa = 0; E = 0 black) values,
 *   - exact zero (exponent byte 0, with and without max mantissas),
 *   - non-finite / extreme exposure (Inf, -Inf, NaN, FLT_MAX, overflow),
 *     including the zero-pixel * Inf case that would otherwise yield NaN,
 *   - the raw (uncompressed) and RLE scanline decode paths,
 *   - req_comp 1/2/3/4 output layouts and alpha handling,
 *   - the public stbi_loadf_from_memory() API plus the exposure setters,
 *   - stage isolation: the new float exposure must not change the separate
 *     8-bit HDR->LDR tonemap output.
 *
 * Build/run (from the tests/ directory):
 *   cc -std=c99 -O2 -Wall -Wextra -I.. test_hdr_exposure.c -lm -o test_hdr_exposure
 *   ./test_hdr_exposure
 *
 * With sanitizers:
 *   cc -std=c99 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
 *      -I.. test_hdr_exposure.c -lm -o /tmp/test_hdr_exposure_asan && /tmp/...
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <stdlib.h>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...)                                                      \
   do {                                                                       \
      ++g_checks;                                                             \
      if (!(cond)) {                                                          \
         ++g_failures;                                                        \
         printf("FAIL %s:%d: ", __FILE__, __LINE__);                          \
         printf(__VA_ARGS__);                                                 \
         printf("\n");                                                        \
      }                                                                       \
   } while (0)

static uint32_t fbits(float v)
{
   uint32_t b;
   memcpy(&b, &v, sizeof(b));
   return b;
}

/* Independent expression of the canonical RGBE channel formula in double. */
static double ref_channel_double(unsigned char mantissa, unsigned char e)
{
   if (e == 0)
      return 0.0;
   return ((double) mantissa + 0.5) * ldexp(1.0, (int) e - (128 + 8));
}

/* Same float operations as the decoder's RGBE stage (exact powers of two
 * for every legal exponent, so this is the expected float result). */
static float ref_channel_float(unsigned char mantissa, unsigned char e)
{
   float scale;
   if (e == 0)
      return 0.0f;
   scale = (float) ldexp(1.0, (int) e - (128 + 8));
   return ((float) mantissa + 0.5f) * scale;
}

typedef struct {
   unsigned char r, g, b, e;
} rgbe_pixel;

/* Edge-case table: zero, negative/positive exponent regions, extremes. */
static const rgbe_pixel EDGE[] = {
   {   0,   0,   0,   0 }, /* E=0: exact black, mantissas ignored            */
   { 255, 255, 255,   0 }, /* E=0 with maximum mantissas: still black        */
   {   0,   0,   0,   1 }, /* smallest nonzero exponent; byte 0 -> 2^-136   */
   {   1,   1,   1,   1 }, /* E=1 with tiny mantissas                         */
   { 255, 255, 255,   1 }, /* darkest exponent, max mantissa (~5.9e-39)      */
   { 128, 128, 128,  23 }, /* boundary called out in the roundtrip test      */
   { 128, 128, 128,  64 }, /* negative-power region: scale 2^(64-136)=2^-72 */
   {   0,   0,   0, 128 }, /* exponent bias: scale 2^-8, byte 0 -> 2^-9      */
   { 255, 255, 255, 128 }, /* bias exponent, max mantissa -> 0.998046875      */
   { 128, 128, 128, 128 }, /* mid mantissa at bias -> 0.501953125           */
   {   1,   2,   3, 128 }, /* arbitrary distinct mantissas                   */
   { 127, 128, 129, 200 }, /* large positive exponent                         */
   { 255, 255, 255, 200 }, /* very bright (~4.7e21)                          */
   {   0,   0,   0, 255 }, /* max exponent, zero mantissa -> ~3.3e35        */
   { 255, 255, 255, 255 }, /* brightest legal RGBE channel (~1.7e38 < FLT_MAX)*/
   { 254, 255, 253, 255 }, /* near-maximum, per-channel variation            */
};
#define N_EDGE ((int) (sizeof(EDGE) / sizeof(EDGE[0])))

/* Build a plain (non-RLE) Radiance HDR memory buffer: width*height raw
 * RGBe quadruples after the header. width < 8 forces the raw scanline path. */
static size_t build_raw_hdr(unsigned char *buf, size_t bufsz, int width, int height,
                            const rgbe_pixel *pixels)
{
   int hdrlen = snprintf((char *) buf, bufsz,
                         "#?RADIANCE\n"
                         "SOFTWARE=test_hdr_exposure\n"
                         "FORMAT=32-bit_rle_rgbe\n"
                         "\n"
                         "-Y %d +X %d\n",
                         height, width);
   size_t datalen = (size_t) width * (size_t) height * 4u;
   if (hdrlen < 0 || (size_t) hdrlen + datalen > bufsz)
      return 0;
   memcpy(buf + hdrlen, pixels, datalen);
   return (size_t) hdrlen + datalen;
}

/* Build a legal RLE HDR buffer with one scanline, width pixels. Each of the
 * four component planes is a single dump run (count byte == width). */
static size_t build_rle_hdr(unsigned char *buf, size_t bufsz, int width,
                            const rgbe_pixel *pixels)
{
   int hdrlen = snprintf((char *) buf, bufsz,
                         "#?RGBE\n"
                         "FORMAT=32-bit_rle_rgbe\n"
                         "\n"
                         "-Y 1 +X %d\n",
                         width);
   size_t pos;
   int c, x;
   if (hdrlen < 0)
      return 0;
   pos = (size_t) hdrlen;

   /* RLE scanline header: magic 2,2 followed by big-endian width. */
   if (pos + 4 + (size_t) 4 * ((size_t) width + 1) > bufsz)
      return 0;
   buf[pos++] = 2;
   buf[pos++] = 2;
   buf[pos++] = (unsigned char) ((width >> 8) & 0xff);
   buf[pos++] = (unsigned char) (width & 0xff);

   for (c = 0; c < 4; ++c) {
      buf[pos++] = (unsigned char) width; /* dump run length (<=128) */
      for (x = 0; x < width; ++x) {
         switch (c) {
            case 0: buf[pos++] = pixels[x].r; break;
            case 1: buf[pos++] = pixels[x].g; break;
            case 2: buf[pos++] = pixels[x].b; break;
            default: buf[pos++] = pixels[x].e; break;
         }
      }
   }
   return pos;
}

static void test_rgb_formula_whitebox(void)
{
   float lut3[256];
   float out[4];
   int i, c;

   stbi__hdr_makelut(lut3, 3);

   /* The LUT itself must encode the file exponent scale exactly. */
   CHECK(lut3[0] == 0.0f, "lut[0] must be exactly 0 (exponent 0)");
   CHECK(fbits(lut3[1]) == 0x00004000u, "lut[1] must be 2^-135 subnormal");
   CHECK(fbits(lut3[128]) == 0x3b800000u, "lut[128] must be 2^-8");
   CHECK(fbits(lut3[255]) == 0x7b000000u, "lut[255] must be 2^119");

   for (i = 0; i < N_EDGE; ++i) {
      const rgbe_pixel *p = &EDGE[i];
      unsigned char in[4] = { p->r, p->g, p->b, p->e };
      stbi__hdr_convert(out, in, 3, lut3);

      for (c = 0; c < 3; ++c) {
         unsigned char m = (c == 0) ? p->r : (c == 1) ? p->g : p->b;
         float expected = ref_channel_float(m, p->e);
         double ref = ref_channel_double(m, p->e);
         char label[128];
         snprintf(label, sizeof label,
                  "edge[%d] ch=%d rgbe=(%u,%u,%u,E=%u): out=%.9g expected=%.9g",
                  i, c, p->r, p->g, p->b, p->e, out[c], expected);
         CHECK(out[c] == expected, "%s (exact RGBE float formula)", label);
         CHECK(isfinite(out[c]), "%s (raw RGBE decode must stay finite)", label);
         CHECK(out[c] >= 0.0f, "%s (RGBE decode is non-negative)", label);
         /* The double reference must agree to within one float ULP-ish. */
         CHECK(fabs((double) out[c] - ref) <= fmax(1e-30, 4.0 * fabs(ref) * 1.2e-7 + 1e-45),
               "%s (matches double RGBE formula)", label);
      }

      /* req_comp == 4 emits an opaque alpha of exactly 1. */
      stbi__hdr_convert(out, in, 4, lut3);
      CHECK(out[3] == 1.0f, "edge[%d] req_comp=4 alpha must be 1", i);

      /* Key bit-exact anchors for the most important extremes. */
      if (i == 0 || i == 1) {
         CHECK(fbits(out[0]) == 0 && fbits(out[1]) == 0 && fbits(out[2]) == 0,
               "edge[%d] E=0 must decode to exact zero bits", i);
      }
      if (i == 2) {
         CHECK(fbits(out[0]) == 0x00002000u && fbits(out[1]) == 0x00002000u &&
               fbits(out[2]) == 0x00002000u, "edge[2] min nonzero must be 2^-136");
      }
      if (i == 8) {
         CHECK(fbits(out[0]) == 0x3f7f8000u, "edge[8] max@E=128 anchor 0.998046875");
      }
      if (i == 14) {
         CHECK(fbits(out[0]) == 0x7eff8000u && fbits(out[1]) == 0x7eff8000u &&
               fbits(out[2]) == 0x7eff8000u, "edge[14] brightest legal anchor");
         CHECK(out[0] < FLT_MAX, "brightest legal RGBE must stay below FLT_MAX");
      }
   }
}

static void test_gray_layout(void)
{
   float lut1[256], lut2[256];
   float out[4];
   unsigned char in[4] = { 10, 20, 30, 128 };

   stbi__hdr_makelut(lut1, 1);
   stbi__hdr_makelut(lut2, 2);

   stbi__hdr_convert(out, in, 1, lut1);
   /* gray = (10+20+30+1.5) * (2^(128-136)/3) = 61.5 * (2^-8/3) */
   {
      float expected = (10.0f + 20.0f + 30.0f + 1.5f) * ((float) ldexp(1.0, -8) / 3.0f);
      CHECK(out[0] == expected, "req_comp=1 gray formula with folded /3");
      CHECK(isfinite(out[0]), "gray output finite");
   }

   stbi__hdr_convert(out, in, 2, lut2);
   {
      float expected = (10.0f + 20.0f + 30.0f + 1.5f) * ((float) ldexp(1.0, -8) / 3.0f);
      CHECK(out[0] == expected, "req_comp=2 gray color channel");
      CHECK(out[1] == 1.0f, "req_comp=2 second channel is constant alpha 1");
   }
}

static void test_exposure_stage_whitebox(void)
{
   float lut3[256];
   float raw[4], scaled[4];
   static const float exposures[] = {
      1.0f, 2.0f, 0.5f, -1.0f, 0.0f, 4.0f, 10.0f, 1e30f, FLT_MAX,
      INFINITY, -INFINITY, NAN
   };
   int ei, i, c;

   stbi__hdr_makelut(lut3, 3);

   for (ei = 0; ei < (int) (sizeof(exposures) / sizeof(exposures[0])); ++ei) {
      float ex = exposures[ei];
      for (i = 0; i < N_EDGE; ++i) {
         const rgbe_pixel *p = &EDGE[i];
         unsigned char in[4] = { p->r, p->g, p->b, p->e };

         stbi__hdr_convert(raw, in, 3, lut3);
         stbi__hdr_convert_exposure(scaled, in, 3, lut3, ex);

         for (c = 0; c < 3; ++c) {
            float v = raw[c];
            char label[160];
            snprintf(label, sizeof label,
                     "exposure=%g edge[%d] ch=%d raw=%.9g scaled=%.9g bits=%08x",
                     ex, i, c, v, scaled[c], fbits(scaled[c]));

            if (v == 0.0f) {
               /* Black invariant: zero reconstructed color stays exactly
                * zero for every exposure, including non-finite ones. */
               CHECK(fbits(scaled[c]) == 0x00000000u, "%s (zero stays +0)", label);
               continue;
            }

            if (ex == 1.0f) {
               CHECK(scaled[c] == v, "%s (exposure 1 is identity)", label);
               continue;
            }

            /* Predictable range normalization policy: the stage returns a
             * finite float in [-FLT_MAX, FLT_MAX]; overflow saturates and
             * NaN exposure maps to deterministic black. */
            CHECK(isfinite(scaled[c]), "%s (output must be finite/predictable)", label);
            CHECK(scaled[c] <= FLT_MAX && scaled[c] >= -FLT_MAX,
                  "%s (within float output range)", label);

            if (isnan(ex)) {
               CHECK(scaled[c] == 0.0f, "%s (NaN exposure -> deterministic 0)", label);
            } else if (isinf(ex) || fabsf(v * ex) > FLT_MAX ||
                       (ex > 0 && (v == FLT_MAX)) || (ex < 0 && v > 0)) {
               /* Any product outside the finite range saturates with sign. */
               float direct = v * ex;
               if (isnan(direct))
                  CHECK(scaled[c] == 0.0f, "%s (NaN product -> 0)", label);
               else if (direct > FLT_MAX)
                  CHECK(fbits(scaled[c]) == 0x7f7fffffu, "%s (positive overflow saturates FLT_MAX)", label);
               else if (direct < -FLT_MAX)
                  CHECK(fbits(scaled[c]) == 0xff7fffffu, "%s (negative overflow saturates -FLT_MAX)", label);
               else
                  CHECK(scaled[c] == direct, "%s (in-range product exact)", label);
            } else {
               /* In-range: ordered decode-then-multiply is the plain float
                * product of the reconstructed value and the exposure. */
               CHECK(scaled[c] == v * ex, "%s (decode then exposure multiply)", label);
            }
         }
      }
   }

   /* Exact ordering anchors: exposure=2 must double the bias-exponent
    * anchor values exactly (power-of-two scaling). */
   {
      unsigned char in[4] = { 255, 255, 255, 128 };
      stbi__hdr_convert_exposure(scaled, in, 3, lut3, 2.0f);
      CHECK(fbits(scaled[0]) == 0x3fff8000u, "2 * 0.998046875 == 1.99609375 exact");

      in[0] = in[1] = in[2] = 128;
      stbi__hdr_convert_exposure(scaled, in, 3, lut3, 4.0f);
      CHECK(scaled[0] == 2.0078125f, "4 * 0.501953125 == 2.0078125 exact");
   }

   /* The alpha channel is not exposure-scaled. */
   {
      unsigned char in[4] = { 255, 255, 255, 255 };
      stbi__hdr_convert_exposure(scaled, in, 4, lut3, 100.0f);
      CHECK(scaled[3] == 1.0f, "req_comp=4 alpha remains 1 under exposure");
      CHECK(fbits(scaled[0]) == 0x7f7fffffu, "bright pixel + exposure 100 saturates");
   }
}

static void test_end_to_end_raw(void)
{
   static unsigned char buf[4096];
   size_t len;
   int w = N_EDGE, h = 1, x, y, n;
   float *img;
   int i, c;

   len = build_raw_hdr(buf, sizeof buf, w, h, EDGE);
   CHECK(len > 0, "raw HDR buffer built");
   CHECK(stbi_is_hdr_from_memory(buf, (int) len) != 0, "stbi_is_hdr detects generated raw HDR");

   /* Default exposure must be identity and match the RGBE formula. */
   stbi_hdr_set_exposure(1.0f);
   stbi_hdr_to_ldr_gamma(2.2f);
   stbi_hdr_to_ldr_scale(1.0f);

   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 0);
   CHECK(img != NULL, "stbi_loadf raw HDR default exposure");
   if (!img) {
      printf("  failure reason: %s\n", stbi_failure_reason());
      return;
   }
   CHECK(x == w && y == h, "raw dimensions %dx%d", x, y);
   CHECK(n == 3, "raw file reports 3 channels (got %d)", n);

   for (i = 0; i < N_EDGE; ++i) {
      const rgbe_pixel *p = &EDGE[i];
      for (c = 0; c < 3; ++c) {
         unsigned char m = (c == 0) ? p->r : (c == 1) ? p->g : p->b;
         float expected = ref_channel_float(m, p->e);
         CHECK(img[i * 3 + c] == expected,
               "e2e raw default edge[%d] ch=%d matches RGBE formula", i, c);
      }
   }
   stbi_image_free(img);

   /* Exposure=2 through the public setter: every value doubles exactly
    * (the largest legal channel doubled is still exactly representable). */
   stbi_hdr_set_exposure(2.0f);
   CHECK(stbi_hdr_get_exposure() == 2.0f, "get_exposure reflects set");
   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 0);
   CHECK(img != NULL, "stbi_loadf raw HDR exposure=2");
   if (img) {
      for (i = 0; i < N_EDGE; ++i) {
         const rgbe_pixel *p = &EDGE[i];
         for (c = 0; c < 3; ++c) {
            unsigned char m = (c == 0) ? p->r : (c == 1) ? p->g : p->b;
            float expected = ref_channel_float(m, p->e) * 2.0f;
            CHECK(img[i * 3 + c] == expected,
                  "e2e raw exposure=2 edge[%d] ch=%d is decode*2 in order", i, c);
         }
      }
      stbi_image_free(img);
   }

   /* The scale-family alias controls the same stage. */
   stbi_hdr_to_hdr_scale(0.5f);
   CHECK(stbi_hdr_get_exposure() == 0.5f, "stbi_hdr_to_hdr_scale aliases exposure");
   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 0);
   if (img) {
      /* EDGE[9] = {128,128,128,128} -> raw 0.501953125, halved -> 0.2509765625 */
      CHECK(fabsf(img[9 * 3 + 0] - 0.2509765625f) < 1e-12f,
            "e2e alias scale=0.5 halves the reconstructed value");
      stbi_image_free(img);
   }

   /* Non-finite exposure end-to-end: deterministic finite saturation, and
    * E=0 black pixels remain exactly zero even under Inf exposure. */
   stbi_hdr_set_exposure(INFINITY);
   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 0);
   if (img) {
      for (i = 0; i < N_EDGE; ++i) {
         int is_black_encoding = (EDGE[i].e == 0);
         for (c = 0; c < 3; ++c) {
            float v = img[i * 3 + c];
            CHECK(isfinite(v), "e2e Inf exposure edge[%d] ch=%d finite", i, c);
            if (is_black_encoding)
               CHECK(fbits(v) == 0, "e2e Inf exposure E=0 pixel stays +0");
            else
               CHECK(fbits(v) == 0x7f7fffffu, "e2e Inf exposure nonzero saturates FLT_MAX");
         }
      }
      stbi_image_free(img);
   }

   stbi_hdr_set_exposure(NAN);
   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 0);
   if (img) {
      for (i = 0; i < N_EDGE * 3; ++i)
         CHECK(img[i] == 0.0f && isfinite(img[i]), "e2e NaN exposure -> deterministic black");
      stbi_image_free(img);
   }

   stbi_hdr_set_exposure(1.0f);
}

static void test_end_to_end_rle(void)
{
   static unsigned char buf[4096];
   size_t len;
   int w = N_EDGE, h = 1, x, y, n;
   float *img;
   int i, c;

   len = build_rle_hdr(buf, sizeof buf, w, EDGE);
   CHECK(len > 0, "RLE HDR buffer built (%u bytes)", (unsigned) len);
   CHECK(stbi_is_hdr_from_memory(buf, (int) len) != 0, "stbi_is_hdr detects RLE HDR");

   stbi_hdr_set_exposure(1.0f);
   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 0);
   CHECK(img != NULL, "stbi_loadf RLE HDR default exposure");
   if (!img) {
      printf("  failure reason: %s\n", stbi_failure_reason());
      return;
   }
   CHECK(x == w && y == h, "RLE dimensions %dx%d", x, y);
   for (i = 0; i < N_EDGE; ++i) {
      const rgbe_pixel *p = &EDGE[i];
      for (c = 0; c < 3; ++c) {
         unsigned char m = (c == 0) ? p->r : (c == 1) ? p->g : p->b;
         float expected = ref_channel_float(m, p->e);
         CHECK(img[i * 3 + c] == expected,
               "e2e RLE default edge[%d] ch=%d matches RGBE formula", i, c);
      }
   }
   stbi_image_free(img);

   stbi_hdr_set_exposure(2.0f);
   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 0);
   if (img) {
      for (i = 0; i < N_EDGE; ++i) {
         const rgbe_pixel *p = &EDGE[i];
         for (c = 0; c < 3; ++c) {
            unsigned char m = (c == 0) ? p->r : (c == 1) ? p->g : p->b;
            float expected = ref_channel_float(m, p->e) * 2.0f;
            CHECK(img[i * 3 + c] == expected,
                  "e2e RLE exposure=2 edge[%d] ch=%d ordered scaling", i, c);
         }
      }
      stbi_image_free(img);
   }
   stbi_hdr_set_exposure(1.0f);
}

static void test_req_comp_layouts(void)
{
   static unsigned char buf[4096];
   size_t len;
   int x, y, n;
   float *img;
   const rgbe_pixel p = { 100, 150, 200, 128 };
   rgbe_pixel one[1];
   one[0] = p;
   len = build_raw_hdr(buf, sizeof buf, 1, 1, one);

   /* req_comp=1: single gray channel = mean of the three reconstructed
    * channels with the +0.5 midpoints folded as +1.5. */
   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 1);
   CHECK(img != NULL, "req_comp=1 load");
   if (img) {
      float expected = (100.0f + 150.0f + 200.0f + 1.5f) * ((float) ldexp(1.0, -8) / 3.0f);
      CHECK(n == 3, "req_comp=1 still reports file comp=3 (got %d)", n);
      CHECK(fabsf(img[0] - expected) <= 1e-7f * fmaxf(1.0f, expected),
            "req_comp=1 gray value %.9g vs %.9g", img[0], expected);
      stbi_image_free(img);
   }

   /* req_comp=2: gray + constant alpha. */
   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 2);
   if (img) {
      float expected = (100.0f + 150.0f + 200.0f + 1.5f) * ((float) ldexp(1.0, -8) / 3.0f);
      CHECK(fabsf(img[0] - expected) <= 1e-7f * fmaxf(1.0f, expected), "req_comp=2 gray");
      CHECK(img[1] == 1.0f, "req_comp=2 alpha = 1");
      stbi_image_free(img);
   }

   /* req_comp=4: RGB + constant alpha, and exposure must not touch alpha. */
   stbi_hdr_set_exposure(3.0f);
   img = stbi_loadf_from_memory(buf, (int) len, &x, &y, &n, 4);
   if (img) {
      CHECK(img[3] == 1.0f, "req_comp=4 alpha = 1 under exposure");
      CHECK(img[0] == ref_channel_float(100, 128) * 3.0f, "req_comp=4 R exposed");
      CHECK(img[1] == ref_channel_float(150, 128) * 3.0f, "req_comp=4 G exposed");
      CHECK(img[2] == ref_channel_float(200, 128) * 3.0f, "req_comp=4 B exposed");
      stbi_image_free(img);
   }
   stbi_hdr_set_exposure(1.0f);
}

static void test_stage_isolation_8bit(void)
{
   static unsigned char buf[4096];
   static unsigned char ldr_a[4096], ldr_b[4096];
   size_t len;
   int x, y, n, x2, y2, n2;
   stbi_uc *a, *b;
   int bytes;

   len = build_raw_hdr(buf, sizeof buf, N_EDGE, 1, EDGE);
   bytes = N_EDGE * 3;

   stbi_hdr_set_exposure(1.0f);
   stbi_hdr_to_ldr_gamma(2.2f);
   stbi_hdr_to_ldr_scale(1.0f);

   a = stbi_load_from_memory(buf, (int) len, &x, &y, &n, 0);
   CHECK(a != NULL, "8-bit HDR load baseline");
   if (!a) return;
   memcpy(ldr_a, a, (size_t) bytes);
   stbi_image_free(a);

   /* The new float exposure must not affect the 8-bit HDR->LDR path. */
   stbi_hdr_set_exposure(1000.0f);
   b = stbi_load_from_memory(buf, (int) len, &x2, &y2, &n2, 0);
   CHECK(b != NULL, "8-bit HDR load with float exposure changed");
   if (b) {
      memcpy(ldr_b, b, (size_t) bytes);
      CHECK(memcmp(ldr_a, ldr_b, (size_t) bytes) == 0,
            "float exposure does not alter the 8-bit HDR->LDR stage");
      stbi_image_free(b);
   }
   stbi_hdr_set_exposure(1.0f);

   /* The legacy HDR->LDR scale still drives the tonemap path as before. */
   stbi_hdr_to_ldr_scale(2.0f); /* stored inverted: darkens relative to default */
   b = stbi_load_from_memory(buf, (int) len, &x2, &y2, &n2, 0);
   if (b) {
      int differs = memcmp(ldr_a, b, (size_t) bytes) != 0;
      CHECK(differs, "stbi_hdr_to_ldr_scale still affects the 8-bit path");
      stbi_image_free(b);
   }
   stbi_hdr_to_ldr_scale(1.0f);
   stbi_hdr_to_ldr_gamma(2.2f);
}

/* Optional smoke test against real HDR files passed on the command line. */
static void test_optional_files(int argc, char **argv)
{
   int ai;
   for (ai = 1; ai < argc; ++ai) {
      int x, y, n;
      float *img = stbi_loadf(argv[ai], &x, &y, &n, 0);
      if (!img) {
         printf("NOTE: could not load optional file %s: %s\n", argv[ai], stbi_failure_reason());
         continue;
      }
      printf("optional HDR %s: %dx%d comp=%d first=%.6g %.6g %.6g\n",
             argv[ai], x, y, n, img[0], img[1 < n ? 1 : 0], img[2 < n ? 2 : 0]);
      stbi_image_free(img);
   }
}

int main(int argc, char **argv)
{
   test_rgb_formula_whitebox();
   test_gray_layout();
   test_exposure_stage_whitebox();
   test_end_to_end_raw();
   test_end_to_end_rle();
   test_req_comp_layouts();
   test_stage_isolation_8bit();
   test_optional_files(argc, argv);

   printf("\nHDR exposure tests: %d checks, %d failures\n", g_checks, g_failures);
   if (g_failures) {
      printf("HDR EXPOSURE TESTS FAILED\n");
      return 1;
   }
   printf("all HDR exposure tests OK!\n");
   return 0;
}
