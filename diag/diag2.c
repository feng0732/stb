/* ASan clipping + hairline precision probe. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

static unsigned char *readfile(const char *path, size_t *len)
{
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); exit(2); }
   fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
   unsigned char *b = malloc((size_t)n);
   if (fread(b, 1, (size_t)n, f) != (size_t)n) exit(2);
   fclose(f); *len = (size_t)n; return b;
}

int main(int argc, char **argv)
{
   if (argc < 2) return 2;
   size_t flen; unsigned char *fd = readfile(argv[1], &flen);
   stbtt_fontinfo info;
   if (!stbtt_InitFont(&info, fd, 0)) return 2;

   /* 1. clipping: overbox glyph U+0042 into deliberately too-small buffers */
   int g = stbtt_FindGlyphIndex(&info, 0x42);
   for (int ppem = 8; ppem <= 32; ppem *= 2) {
      float scale = stbtt_ScaleForMappingEmToPixels(&info, (float)ppem);
      int ix0,iy0,ix1,iy1;
      stbtt_GetGlyphBitmapBox(&info, g, scale,scale, &ix0,&iy0,&ix1,&iy1);
      int pw = ix1-ix0, ph = iy1-iy0;
      int cw = pw > 4 ? pw/2 : 1, ch = ph > 4 ? ph/2 : 1;
      unsigned char *bm = calloc((size_t)cw*ch + 8, 1); /* red zone would be ASan guard */
      stbtt_MakeGlyphBitmap(&info, bm, cw, ch, cw, scale, scale, g);
      printf("clip ppem=%d proper=%dx%d given=%dx%d OK (no overflow)\n", ppem, pw,ph,cw,ch);
      free(bm);
   }

   /* 2. hairline U+0043: exact per-pixel coverage across ppems */
   g = stbtt_FindGlyphIndex(&info, 0x43);
   for (int ppem = 4; ppem <= 48; ppem += 2) {
      float scale = stbtt_ScaleForMappingEmToPixels(&info, (float)ppem);
      int ix0,iy0,ix1,iy1;
      stbtt_GetGlyphBitmapBox(&info, g, scale,scale, &ix0,&iy0,&ix1,&iy1);
      int w = ix1-ix0, h = iy1-iy0;
      if (w <= 0 || h <= 0) { printf("hairline ppem=%d EMPTY BITMAP w=%d h=%d\n", ppem, w,h); continue; }
      unsigned char *bm = calloc((size_t)w*h,1);
      stbtt_MakeGlyphBitmap(&info, bm, w,h,w, scale,scale, g);
      long sum = 0; int nz = 0, maxv = 0;
      for (int i = 0; i < w*h; ++i) { sum += bm[i]; if (bm[i]) ++nz; if (bm[i]>maxv) maxv=bm[i]; }
      /* geometric expected stem width in px */
      double stem_px = 6.0 * (double)ppem / 1000.0;
      printf("hairline ppem=%2d stemWidth=%.4fpx wh=(%d,%d) nz=%d maxAlpha=%3d avgAlphaOnStem=%.2f\n",
             ppem, stem_px, w, h, nz, maxv, nz ? (double)sum/nz : 0.0);
      free(bm);
   }

   /* 3. negative-coordinate glyph U+0041 origin relationship: xoff must be negative */
   g = stbtt_FindGlyphIndex(&info, 0x41);
   for (int ppem = 6; ppem <= 24; ppem += 6) {
      float scale = stbtt_ScaleForMappingEmToPixels(&info, (float)ppem);
      int ix0,iy0,ix1,iy1;
      stbtt_GetGlyphBitmapBox(&info, g, scale,scale, &ix0,&iy0,&ix1,&iy1);
      int adv, lsb; stbtt_GetGlyphHMetrics(&info, g, &adv, &lsb);
      printf("negglyph ppem=%d xoff=%d yoff=%d scaledAdv=%.3f scaledLsb=%.3f\n",
             ppem, ix0, iy0, scale*adv, scale*lsb);
   }
   free(fd);
   return 0;
}
