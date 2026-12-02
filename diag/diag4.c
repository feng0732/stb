/* Compound glyph probe: compare stbtt shape vertex counts vs raw glyf header. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

static unsigned char *readfile(const char *p, size_t *l) {
   FILE *f=fopen(p,"rb"); if(!f){perror(p);exit(2);}
   fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
   unsigned char *b=malloc((size_t)n);
   if(fread(b,1,(size_t)n,f)!=(size_t)n) exit(2);
   fclose(f); *l=(size_t)n; return b;
}

int main(int argc, char **argv) {
   if (argc < 2) return 2;
   size_t fl; unsigned char *fd = readfile(argv[1], &fl);
   stbtt_fontinfo info;
   if (!stbtt_InitFont(&info, fd, 0)) return 2;
   /* probe a range of codepoints including accents; report contour/vertex stats */
   static const int cps[] = {'A','E',0xC9 /* É */, 0xE9 /* é */, 0xC4 /* Ä */,
                             0x1E82 /* Ẃ */, 0x1EC7 /* ặ */, 0x2014 /* em dash */,
                             0x4e2d /* 中 */, 0x2603, 0x0041};
   for (unsigned i = 0; i < sizeof(cps)/sizeof(cps[0]); ++i) {
      int cp = cps[i];
      int g = stbtt_FindGlyphIndex(&info, cp);
      stbtt_vertex *v = NULL;
      int nv = stbtt_GetGlyphShape(&info, g, &v);
      int moves = 0, lines = 0, curves = 0;
      for (int k = 0; k < nv; ++k) {
         if (v[k].type == STBTT_vmove) ++moves;
         else if (v[k].type == STBTT_vline) ++lines;
         else if (v[k].type == STBTT_vcurve) ++curves;
      }
      int x0,y0,x1,y1; int hb = stbtt_GetGlyphBox(&info,g,&x0,&y0,&x1,&y1);
      int adv,lsb; stbtt_GetGlyphHMetrics(&info,g,&adv,&lsb);
      printf("U+%04X g=%4d empty=%d hasbox=%d verts=%4d contours(move)=%3d line=%4d curve=%4d box=(%d,%d)-(%d,%d) adv=%d lsb=%d\n",
             cp, g, stbtt_IsGlyphEmpty(&info,g), hb, nv, moves, lines, curves, x0,y0,x1,y1, adv, lsb);
      stbtt_FreeShape(&info, v);
   }
   free(fd);
   return 0;
}
