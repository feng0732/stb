/* Boundary probes: zero scale, missing glyph (.notdef path), DejaVu compound. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

static unsigned char *readfile(const char *p, size_t *l) {
   FILE *f = fopen(p,"rb"); if(!f){perror(p);exit(2);}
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

   /* missing codepoint -> glyph 0 */
   int g0 = stbtt_FindGlyphIndex(&info, 0x2603); /* snowman, likely absent in synth */
   int empty0 = stbtt_IsGlyphEmpty(&info, g0);
   int bx0,by0,bx1,by1;
   stbtt_GetGlyphBox(&info, g0, &bx0,&by0,&bx1,&by1);
   printf("missing U+2603 -> glyph=%d empty=%d box=(%d,%d)-(%d,%d)\n", g0, empty0, bx0,by0,bx1,by1);

   /* zero scale behavior of GetGlyphBitmapSubpixel (public API documented guard) */
   int w,h,xoff,yoff;
   unsigned char *bm = stbtt_GetGlyphBitmapSubpixel(&info, 0.0f, 0.0f, 0,0, g0, &w,&h,&xoff,&yoff);
   printf("scale=0 -> bitmap=%s w=%d h=%d\n", bm ? "non-null" : "NULL", w, h);
   free(bm);
   bm = stbtt_GetGlyphBitmapSubpixel(&info, 0.0f, 0.03f, 0,0, g0, &w,&h,&xoff,&yoff);
   printf("scale_x=0,scale_y=0.03 -> bitmap=%s w=%d h=%d\n", bm ? "non-null" : "NULL", w, h);
   free(bm);

   /* negative scale: not a supported input, document what happens */
   float sc = stbtt_ScaleForMappingEmToPixels(&info, 12.0f);
   int ix0,iy0,ix1,iy1;
   stbtt_GetGlyphBitmapBoxSubpixel(&info, g0, -sc, sc, 0,0, &ix0,&iy0,&ix1,&iy1);
   printf("negative scale_x box: [%d,%d,%d,%d] (w=%d)\n", ix0,iy0,ix1,iy1, ix1-ix0);

   /* scale-y-only box inversion check on a real glyph */
   int gA = stbtt_FindGlyphIndex(&info, 'A');
   stbtt_GetGlyphBitmapBox(&info, gA, sc, sc, &ix0,&iy0,&ix1,&iy1);
   printf("glyph A ppem12 box[%d,%d,%d,%d] wh=(%d,%d)\n", ix0,iy0,ix1,iy1, ix1-ix0, iy1-iy0);

   free(fd);
   return 0;
}
