/* DejaVu-style small-size feature probe: for a set of punctuation/thin
 * codepoints, prints bitmap dimensions, nonzero pixel count and coverage
 * across the ppem range where sub-pixel collapse occurs. Also documents the
 * horizontal-edge collapse of em-dash and the width 2->1 jump of the bar. */
#include <stdio.h>
#include <stdlib.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

static unsigned char *readfile(const char *p, size_t *l) {
   FILE *f = fopen(p,"rb"); if (!f) { perror(p); exit(2); }
   fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
   unsigned char *b=malloc((size_t)n);
   if (fread(b,1,(size_t)n,f)!=(size_t)n) exit(2);
   fclose(f); *l=(size_t)n; return b;
}

int main(int argc, char **argv) {
   if (argc < 2) { fprintf(stderr, "usage: %s font.ttf\n", argv[0]); return 2; }
   size_t fl; unsigned char *fd = readfile(argv[1], &fl);
   stbtt_fontinfo info;
   if (!stbtt_InitFont(&info, fd, 0)) return 2;
   int cps[] = {0x69, 0x2E, 0x3A, 0x27, 0x7C, 0x2014};
   int ppems[] = {5, 6, 7, 8, 10, 12, 16};
   for (unsigned q = 0; q < sizeof(cps)/sizeof(cps[0]); ++q) {
      int g = stbtt_FindGlyphIndex(&info, cps[q]);
      int x0,y0,x1,y1;
      stbtt_GetGlyphBox(&info, g, &x0,&y0,&x1,&y1);
      int adv, lsb;
      stbtt_GetGlyphHMetrics(&info, g, &adv, &lsb);
      printf("U+%04X g=%d glyfBox=(%d,%d)-(%d,%d) size=(%d x %d) adv=%d\n",
             cps[q], g, x0,y0,x1,y1, x1-x0, y1-y0, adv);
      for (unsigned k = 0; k < sizeof(ppems)/sizeof(ppems[0]); ++k) {
         int pp = ppems[k];
         float sc = stbtt_ScaleForMappingEmToPixels(&info, (float)pp);
         int ix0,iy0,ix1,iy1;
         stbtt_GetGlyphBitmapBox(&info, g, sc,sc, &ix0,&iy0,&ix1,&iy1);
         int w = ix1-ix0, h = iy1-iy0;
         long sum = -1; int nz = -1;
         if (w > 0 && h > 0) {
            unsigned char *bm = calloc((size_t)w*h,1);
            stbtt_MakeGlyphBitmap(&info, bm, w,h,w, sc,sc, g);
            sum = 0; nz = 0;
            for (int i = 0; i < w*h; ++i) { sum += bm[i]; if (bm[i]) ++nz; }
            free(bm);
         }
         printf("  ppem=%2d wh=(%2d,%2d) nz=%3d coverage=%ld\n", pp, w, h, nz, sum);
      }
   }
   free(fd);
   return 0;
}
