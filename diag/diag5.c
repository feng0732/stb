/* Out-of-range glyph index + flattening flatness boundary probe. */
#include <stdio.h>
#include <stdlib.h>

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
   printf("numGlyphs via maxp behavior tested through API:\n");
   int bogus[] = {9999, 0x7fffffff};
   for (unsigned i = 0; i < sizeof(bogus)/sizeof(bogus[0]); ++i) {
      int g = bogus[i];
      int empty = stbtt_IsGlyphEmpty(&info, g);
      int x0,y0,x1,y1; int hb = stbtt_GetGlyphBox(&info,g,&x0,&y0,&x1,&y1);
      stbtt_vertex *v = NULL;
      int nv = stbtt_GetGlyphShape(&info, g, &v);
      printf(" glyph=%d -> empty=%d hasbox=%d shapeVerts=%d (glyf-path guarded)\n",
             g, empty, hb, nv);
      stbtt_FreeShape(&info, v);
   }
   /* HMetrics has NO range check: only run negative probe on synth font to
      document the unchecked table read; keep it opt-in via 2nd arg. */
   if (argc > 2) {
      int adv, lsb;
      stbtt_GetGlyphHMetrics(&info, -5, &adv, &lsb);
      printf(" GetGlyphHMetrics(-5) returned adv=%d lsb=%d (unchecked table read)\n", adv, lsb);
   }
   free(fd);
   return 0;
}
