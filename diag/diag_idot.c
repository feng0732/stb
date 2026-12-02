/* Raw-alpha small-size probe: prints exact coverage bytes per pixel row so
 * low-alpha features (e.g. the i tittle) cannot be misread through an ASCII
 * threshold. Also builds the same probe under RASTERIZER_VERSION=1 by passing
 * -DSTBTT_RASTERIZER_VERSION=1 at compile time. */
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
   if (argc < 2) { fprintf(stderr, "usage: %s font.ttf [first_ppem] [last_ppem]\n", argv[0]); return 2; }
   size_t fl; unsigned char *fd = readfile(argv[1], &fl);
   stbtt_fontinfo fi;
   if (!stbtt_InitFont(&fi, fd, 0)) return 2;
   int g = stbtt_FindGlyphIndex(&fi, 0x69); /* lowercase i */
   int p0 = argc > 2 ? atoi(argv[2]) : 4;
   int p1 = argc > 3 ? atoi(argv[3]) : 10;
#if STBTT_RASTERIZER_VERSION == 1
   printf("rasterizer v1, glyph i=%d\n", g);
#else
   printf("rasterizer v2 (default), glyph i=%d\n", g);
#endif
   for (int pp = p0; pp <= p1; ++pp) {
      float sc = stbtt_ScaleForMappingEmToPixels(&fi, (float)pp);
      int x0,y0,x1,y1;
      stbtt_GetGlyphBitmapBox(&fi, g, sc,sc, &x0,&y0,&x1,&y1);
      int w=x1-x0, h=y1-y0;
      if (w <= 0 || h <= 0) { printf("ppem=%d EMPTY wh=%dx%d\n", pp, w, h); continue; }
      unsigned char *bm = calloc((size_t)w*h,1);
      stbtt_MakeGlyphBitmap(&fi, bm, w,h,w, sc,sc, g);
      long sum=0; int nz=0;
      for (int i=0;i<w*h;++i){ sum+=bm[i]; if(bm[i])++nz; }
      printf("ppem=%d box[%d,%d,%d,%d] wh=%dx%d nz=%d coverage=%ld rows(top first):\n",
             pp, x0,y0,x1,y1, w,h, nz, sum);
      for (int y=0;y<h;++y) {
         printf("  y=%3d:", y0+y);
         for (int x=0;x<w;++x) printf(" %3d", bm[y*w+x]);
         printf("\n");
      }
      free(bm);
   }
   free(fd);
   return 0;
}
