/* Diagnostic harness for stb_truetype hinting/rasterization boundary analysis.
 * Usage: diag1 <font.ttf> [codepoint ...]
 * Reports per-ppem bitmap boxes, coverage sums, advances, empty-glyph and
 * clipping behavior. No modification of stb_truetype.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

static unsigned char *readfile(const char *path, size_t *len)
{
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); exit(2); }
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   unsigned char *b = (unsigned char*)malloc((size_t)n);
   if (fread(b, 1, (size_t)n, f) != (size_t)n) { perror("fread"); exit(2); }
   fclose(f);
   *len = (size_t)n;
   return b;
}

static long coverage_sum(const unsigned char *bm, int w, int h)
{
   long s = 0;
   for (int i = 0; i < w*h; ++i) s += bm[i];
   return s;
}

static int nonzero_pixels(const unsigned char *bm, int w, int h)
{
   int n = 0;
   for (int i = 0; i < w*h; ++i) if (bm[i]) ++n;
   return n;
}

static void dump_bitmap(const unsigned char *bm, int w, int h, const char *tag)
{
   printf("  bitmap[%s] %dx%d:\n", tag, w, h);
   for (int y = 0; y < h; ++y) {
      printf("   |");
      for (int x = 0; x < w; ++x) {
         unsigned char c = bm[y*w+x];
         putchar(c == 0 ? ' ' : c < 85 ? '.' : c < 170 ? 'o' : '@');
      }
      printf("|\n");
   }
}

int main(int argc, char **argv)
{
   if (argc < 2) { fprintf(stderr, "usage: %s font.ttf [codepoints...]\n", argv[0]); return 2; }
   size_t flen;
   unsigned char *fdata = readfile(argv[1], &flen);
   stbtt_fontinfo info;
   if (!stbtt_InitFont(&info, fdata, 0)) { fprintf(stderr, "InitFont failed\n"); return 2; }

   int upem = 0;
   /* head.unitsPerEm at info.head+18 */
   {
      /* stbtt_fontinfo exposes head offset; read via known struct layout is
         not public, so use ScaleForMappingEmToPixels(1.0)=1/upem instead. */
   }
   float s1em = stbtt_ScaleForMappingEmToPixels(&info, 1.0f);
   upem = (int) lroundf(1.0f / s1em);
   int fascent, fdescent, flinegap;
   stbtt_GetFontVMetrics(&info, &fascent, &fdescent, &flinegap);
   int fx0,fy0,fx1,fy1;
   stbtt_GetFontBoundingBox(&info, &fx0,&fy0,&fx1,&fy1);
   printf("font=%s upem=%d hhea ascent=%d descent=%d lineGap=%d fontBBox=(%d,%d)-(%d,%d)\n",
          argv[1], upem, fascent, fdescent, flinegap, fx0,fy0,fx1,fy1);

   int cps[64]; int ncp = 0;
   for (int i = 2; i < argc && ncp < 64; ++i) cps[ncp++] = (int)strtol(argv[i], NULL, 0);
   if (ncp == 0) { cps[ncp++] = 'A'; cps[ncp++] = 'i'; cps[ncp++] = ' '; cps[ncp++] = 0x4e2d; }

   static const int ppems[] = {6, 8, 10, 12, 16, 24, 32, 48};
   for (int ci = 0; ci < ncp; ++ci) {
      int cp = cps[ci];
      int g = stbtt_FindGlyphIndex(&info, cp);
      int gx0,gy0,gx1,gy1;
      int hasbox = stbtt_GetGlyphBox(&info, g, &gx0,&gy0,&gx1,&gy1);
      int adv, lsb;
      stbtt_GetGlyphHMetrics(&info, g, &adv, &lsb);
      printf("\n=== codepoint U+%04X glyph=%d empty=%d hasbox=%d glyfBox=(%d,%d)-(%d,%d) adv=%d lsb=%d ===\n",
             cp, g, stbtt_IsGlyphEmpty(&info, g), hasbox, gx0,gy0,gx1,gy1, adv, lsb);

      for (size_t pi = 0; pi < sizeof(ppems)/sizeof(ppems[0]); ++pi) {
         int ppem = ppems[pi];
         float scale = stbtt_ScaleForMappingEmToPixels(&info, (float)ppem);
         int ix0,iy0,ix1,iy1;
         stbtt_GetGlyphBitmapBox(&info, g, scale, scale, &ix0,&iy0,&ix1,&iy1);
         int w = ix1-ix0, h = iy1-iy0;
         unsigned char *bm = NULL;
         long csum = -1; int nz = -1;
         if (w > 0 && h > 0) {
            bm = (unsigned char*)calloc((size_t)w*h, 1);
            stbtt_MakeGlyphBitmap(&info, bm, w,h,w, scale,scale, g);
            csum = coverage_sum(bm, w, h);
            nz = nonzero_pixels(bm, w, h);
         }
         printf(" ppem=%2d scale=%.6f bbox[%d,%d,%d,%d] wh=(%d,%d) coverage=%ld nzPx=%d scaledAdv=%.3f\n",
                ppem, scale, ix0,iy0,ix1,iy1, w,h, csum, nz, scale*adv);
         if (bm && (ppem <= 12 || ppem == 16) && w <= 40 && h <= 40)
            dump_bitmap(bm, w, h, "normal");
         free(bm);
      }

      /* subpixel shift sweep at ppem=12: show coverage and bitmap box changes */
      {
         int ppem = 12;
         float scale = stbtt_ScaleForMappingEmToPixels(&info, (float)ppem);
         printf(" -- subpixel shift_x sweep @ppem12 (box, coverage, nonzero):\n");
         for (int k = 0; k <= 10; ++k) {
            float shx = k / 10.0f;
            int ix0,iy0,ix1,iy1;
            stbtt_GetGlyphBitmapBoxSubpixel(&info, g, scale,scale, shx,0.0f, &ix0,&iy0,&ix1,&iy1);
            int w = ix1-ix0, h = iy1-iy0;
            long csum = 0; int nz = 0;
            if (w > 0 && h > 0) {
               unsigned char *bm = (unsigned char*)calloc((size_t)w*h,1);
               stbtt_MakeGlyphBitmapSubpixel(&info, bm, w,h,w, scale,scale, shx,0.0f, g);
               csum = coverage_sum(bm,w,h); nz = nonzero_pixels(bm,w,h);
               free(bm);
            }
            printf("   shift=%.1f box[%d,%d,%d,%d] wh=(%d,%d) coverage=%ld nzPx=%d\n",
                   shx, ix0,iy0,ix1,iy1, w,h, csum, nz);
         }
      }

      /* undersized output buffer clipping test: allocate 1x1 smaller than box */
      {
         int ppem = 32;
         float scale = stbtt_ScaleForMappingEmToPixels(&info, (float)ppem);
         int ix0,iy0,ix1,iy1;
         stbtt_GetGlyphBitmapBox(&info, g, scale,scale, &ix0,&iy0,&ix1,&iy1);
         int w = ix1-ix0, h = iy1-iy0;
         if (w > 2 && h > 2) {
            int cw = w-1, ch = h-1; /* deliberately too small */
            unsigned char *bm = (unsigned char*)calloc((size_t)cw*ch,1);
            stbtt_MakeGlyphBitmap(&info, bm, cw,ch,cw, scale,scale, g);
            printf(" -- clipped buffer test: proper=%dx%d given=%dx%d (rasterizer must clip, not overflow)\n",
                   w,h,cw,ch);
            free(bm);
         }
      }
   }
   free(fdata);
   return 0;
}
