/*
 * test_png_write_contract.c
 *
 * Lossless encoding-contract unit tests for the PNG writer in
 * stb_image_write.h.
 *
 * The suite treats the whole PNG write path as ONE contract anchored in the
 * PNG (ISO/IEC 15948 / RFC 2083) and zlib (RFC 1950/1951) specifications
 * and in the original pixel buffer the caller supplied:
 *
 *   1. Row layout  - source rows are read at the caller's stride; bytes
 *                    between row end and the next row (in-memory padding)
 *                    are NOT image content and must never reach the PNG.
 *   2. Filtering  - every emitted scanline carries a legal PNG filter type
 *                    (0..4) and the spec reconstruction in this file
 *                    recovers the exact original pixels (all five filters,
 *                    forced and auto-selected, including first-row edge
 *                    cases).
 *   3. Stream org. - the file is a well-formed PNG chunk stream (signature,
 *                    CRC-checked chunks, IHDR/IEND ordering) wrapping one
 *                    well-formed zlib stream (CMF/FLG constraints, RFC1951
 *                    deflate blocks, Adler-32 trailer).  The independent
 *                    decoder below is written from those specifications and
 *                    does NOT use stb_image or system zlib.
 *   4. Invariance  - sweeping compression level, forced filter, image size
 *                    and compressibility (flat / gradient-like /
 *                    incompressible) changes only the encoded bytes'
 *                    strategy and size; structure, integrity and the
 *                    recovered pixels are identical.
 *   5. Oracles     - the same bytes are also decoded by the library's own
 *                    stb_image reader and compared against the original
 *                    pixels with the agreed top-down orientation
 *                    (stbi_flip_vertically_on_write is exercised both ways).
 *
 * Everything is deterministic: pixel data comes from fixed formulas / a
 * fixed template / a fixed-seed hash; no clock, no random source is used.
 *
 * Build (offline, only the system C toolchain and the repo headers):
 *
 *   cc -std=c11 -Wall -Wextra -I.. test_png_write_contract.c -lm \
 *      -o /tmp/test_png_write_contract
 *   /tmp/test_png_write_contract [dump-dir]
 *
 * With a dump-dir argument the suite writes every generated PNG and a
 * manifest.tsv into that directory (used by the optional Python/zlib
 * cross-oracle tests/test_png_contract_oracle.py and for manual inspection
 * with other image tools).  Without the argument the suite is fully
 * in-memory.  Exit status is 0 on success, 1 on any contract violation.
 *
 * A convenience runner that also builds with clang, checks byte-for-byte
 * reproducibility across two runs and runs the Python oracle is
 * tests/run_png_write_contract.sh.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>

/* The library under test plus the in-repo reader used as the library oracle.
 * "../" keeps this build working regardless of the include path used. */
#define STB_IMAGE_IMPLEMENTATION
#include "../stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../stb_image_write.h"

/* ----------------------------------------------------------------------- */
/* Minimal assertion harness                                                */
/* ----------------------------------------------------------------------- */

static int g_checks = 0;
static int g_failures = 0;

#define CHECK_MSG(cond, msg) do {                                          \
   g_checks++;                                                             \
   if (!(cond)) {                                                          \
      g_failures++;                                                        \
      printf("        FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));      \
   }                                                                       \
} while (0)

static void section_begin(const char *name)
{
   printf("\n[section] %s\n", name);
}

/* ----------------------------------------------------------------------- */
/* Deterministic original-pixel patterns                                     */
/* ----------------------------------------------------------------------- */

enum {
   PAT_COORD = 0,  /* formula of (x,y,channel): channel/row/column sensitive */
   PAT_F6X5  = 1,  /* asymmetric 6x5 "F" template with red/blue encoding    */
   PAT_FLAT  = 2,  /* constant per channel: maximally compressible          */
   PAT_NOISE = 3   /* fixed-seed hash bytes: incompressible                 */
};

/* Color type / channel count mapping mandated by the PNG specification
 * and used by stb_image_write's ctype[] table:
 *   comp 1 -> color type 0 (grayscale)
 *   comp 2 -> color type 4 (grayscale + alpha)
 *   comp 3 -> color type 2 (RGB)
 *   comp 4 -> color type 6 (RGBA)                                    */
static int png_color_type_for_comp(int comp)
{
   static const int ct[5] = { -1, 0, 4, 2, 6 };
   return (comp >= 1 && comp <= 4) ? ct[comp] : -1;
}

static uint8_t pattern_value(int kind, int w, int h, int x, int y, int c,
                             uint32_t seed)
{
   (void)w;
   (void)h;
   switch (kind) {
      case PAT_COORD:
         /* Small linear mix; every channel has a distinct offset and the
          * value depends on both coordinates, so channel swaps, row
          * swaps/orientation flips and stride mistakes all change it. */
         return (uint8_t)((x * 37 + y * 91 + c * 53 + 17) & 0xff);

      case PAT_FLAT: {
         static const uint8_t per_channel[4] = { 11, 22, 33, 44 };
         return per_channel[c & 3];
      }

      case PAT_NOISE: {
         /* Deterministic avalanche hash (same operations are mirrored in
          * the Python oracle).  No PRNG state, no clock. */
         uint32_t hv = (uint32_t)((unsigned)x * 2654435761u)
                     ^ (uint32_t)((unsigned)y * 2246822519u)
                     ^ (uint32_t)((unsigned)c * 3266489917u)
                     ^ seed;
         hv ^= hv << 13;
         hv ^= hv >> 17;
         hv ^= hv << 5;
         return (uint8_t)(hv & 0xffu);
      }

      case PAT_F6X5: {
         /* The same asymmetric 6x5 template used by the upstream
          * image_write_test: an "F" with no rotational symmetry.  RGB
          * encodes foreground as (255,0,0) and background as
          * (0,0,255) so R<->B swaps are immediately visible. */
         static const char *const templ[5] = {
            ".****.",
            ".*....",
            ".***..",
            ".*....",
            ".*...."
         };
         if (w != 6 || h != 5 || x < 0 || x >= 6 || y < 0 || y >= 5)
            return 0;
         {
            int on = (templ[y][x] == '*');
            if (c == 0) return (uint8_t)(on ? 255 : 0);  /* R */
            if (c == 1) return 0;                        /* G */
            return (uint8_t)(on ? 0 : 255);              /* B */
         }
      }
   }
   return 0;
}

typedef struct {
   const char *name;
   int w, h, comp;
   int kind;
   int pad;          /* extra bytes appended to each row: stride = w*comp+pad;
                      * pad < 0 means pass stride_bytes = 0 (library default) */
   int flip;         /* value passed to stbi_flip_vertically_on_write */
   int level;        /* stbi_write_png_compression_level */
   int force_filter;  /* stbi_write_force_png_filter: -1 auto, 0..4 forced */
   uint32_t seed;
} Case;

static void make_case(Case *c, const char *name, int w, int h, int comp,
                       int kind, int pad, int flip, int level,
                       int force_filter, uint32_t seed)
{
   memset(c, 0, sizeof(*c));
   c->name = name;
   c->w = w;
   c->h = h;
   c->comp = comp;
   c->kind = kind;
   c->pad = pad;
   c->flip = flip;
   c->level = level;
   c->force_filter = force_filter;
   c->seed = seed;
}

static int case_stride(const Case *c)
{
   int tight = c->w * c->comp;
   return c->pad < 0 ? tight : tight + c->pad;
}

/* Pixel that must appear at PNG output row `row` (top-down), column x,
 * channel ch, after applying the writer's agreed vertical orientation. */
static uint8_t expected_png_value(const Case *c, int row, int x, int ch)
{
   int source_row = c->flip ? (c->h - 1 - row) : row;
   return pattern_value(c->kind, c->w, c->h, x, source_row, ch, c->seed);
}

/* Build the caller-owned source raster.  Every byte is initialized to a
 * fixed sentinel; the valid w*comp bytes of each row are the original
 * pixels and the remaining `pad` bytes are deliberately garbage that must
 * never influence the PNG. */
static uint8_t *build_source(const Case *c, size_t *out_size)
{
   int stride = case_stride(c);
   size_t total = (size_t)stride * (size_t)c->h;
   uint8_t *src = (uint8_t *)malloc(total ? total : 1);
   int y, x, ch;
   size_t i;
   if (!src)
      return NULL;
   for (i = 0; i < total; ++i)
      src[i] = (uint8_t)(0xA5u
                         ^ (uint8_t)((i * 0x9E37u) & 0xFFu)
                         ^ (uint8_t)((i >> 8) & 0xFFu));
   for (y = 0; y < c->h; ++y)
      for (x = 0; x < c->w; ++x)
         for (ch = 0; ch < c->comp; ++ch)
            src[(size_t)y * (size_t)stride + (size_t)x * c->comp + ch] =
               pattern_value(c->kind, c->w, c->h, x, y, ch, c->seed);
   if (out_size)
      *out_size = total;
   return src;
}

/* ----------------------------------------------------------------------- */
/* Optional artifact dumping for external / Python cross-validation        */
/* ----------------------------------------------------------------------- */

static const char *g_dump_dir = NULL;
static FILE *g_manifest = NULL;

static void dump_artifact(const Case *c, const uint8_t *png, size_t len)
{
   char path[640];
   FILE *f;
   if (!g_dump_dir)
      return;
   snprintf(path, sizeof(path), "%s/%s.png", g_dump_dir, c->name);
   f = fopen(path, "wb");
   if (!f) {
      printf("        (dump skipped, cannot open %s)\n", path);
      return;
   }
   if (fwrite(png, 1, len, f) != len)
      printf("        (dump short write on %s)\n", path);
   fclose(f);
   if (g_manifest) {
      fprintf(g_manifest, "%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%u\t%d\n",
              c->name, c->w, c->h, c->comp, c->kind, c->pad, c->flip,
              c->level, c->seed, c->force_filter);
   }
}

static uint8_t *read_file_all(const char *path, size_t *out_len)
{
   FILE *f = fopen(path, "rb");
   long sz;
   uint8_t *buf;
   size_t rd;
   if (!f)
      return NULL;
   if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
   sz = ftell(f);
   if (sz < 0) { fclose(f); return NULL; }
   if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
   buf = (uint8_t *)malloc((size_t)sz ? (size_t)sz : 1);
   if (!buf) { fclose(f); return NULL; }
   rd = fread(buf, 1, (size_t)sz, f);
   fclose(f);
   if (rd != (size_t)sz) { free(buf); return NULL; }
   if (out_len)
      *out_len = (size_t)sz;
   return buf;
}

/* ----------------------------------------------------------------------- */
/* Independent format judge: CRC-32 / Adler-32 (PNG and zlib standards)    */
/* ----------------------------------------------------------------------- */

static uint32_t j_crc32(const uint8_t *p, size_t n)
{
   static uint32_t table[256];
   static int table_ready = 0;
   uint32_t crc = 0xFFFFFFFFu;
   size_t i;
   int k;
   if (!table_ready) {
      for (k = 0; k < 256; ++k) {
         uint32_t c = (uint32_t)k;
         int bit;
         for (bit = 0; bit < 8; ++bit)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
         table[k] = c;
      }
      table_ready = 1;
   }
   for (i = 0; i < n; ++i)
      crc = table[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
   return crc ^ 0xFFFFFFFFu;
}

static uint32_t j_adler32(const uint8_t *p, size_t n)
{
   uint32_t s1 = 1u, s2 = 0u;
   size_t i;
   for (i = 0; i < n; ++i) {
      s1 += p[i];
      s2 += s1;
      /* Reduce periodically to keep the arithmetic small; 65521 is the
       * largest prime below 65536 and the Adler modulus. */
      if ((i & 0xFFF) == 0xFFF) {
         s1 %= 65521u;
         s2 %= 65521u;
      }
   }
   s1 %= 65521u;
   s2 %= 65521u;
   return (s2 << 16) | s1;
}

static uint32_t read_be32(const uint8_t *p)
{
   return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
        | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* ----------------------------------------------------------------------- */
/* Independent RFC 1951 DEFLATE decoder (stored + fixed + dynamic Huffman)  */
/* ----------------------------------------------------------------------- */

typedef struct {
   const uint8_t *p;
   size_t n;
   size_t pos;     /* next input byte to load */
   uint32_t cur;   /* byte currently being consumed bit-by-bit */
   int have;       /* valid bits left in cur (consumed LSB first) */
   int err;
} BitReader;

static void br_init(BitReader *b, const uint8_t *p, size_t n)
{
   b->p = p; b->n = n; b->pos = 0; b->cur = 0; b->have = 0; b->err = 0;
}

static int br_bit(BitReader *b)
{
   int v;
   if (b->err)
      return -1;
   if (b->have == 0) {
      if (b->pos >= b->n) { b->err = 1; return -1; }
      b->cur = b->p[b->pos++];
      b->have = 8;
   }
   v = (int)(b->cur & 1u);
   b->cur >>= 1;
   --b->have;
   return v;
}

static unsigned br_bits(BitReader *b, int n)
{
   unsigned v = 0;
   int i;
   for (i = 0; i < n; ++i) {
      int bit = br_bit(b);
      if (bit < 0) { b->err = 1; return 0; }
      v |= (unsigned)bit << i;
   }
   return v;
}

/* Discard the unconsumed tail of the current byte (byte alignment). */
static void br_align(BitReader *b)
{
   b->have = 0;
}

typedef struct {
   uint8_t *p;
   size_t n;
   size_t cap;
} DynBuf;

static int db_reserve(DynBuf *d, size_t extra)
{
   if (d->n + extra <= d->cap)
      return 0;
   {
      size_t cap = d->cap ? d->cap : 4096;
      uint8_t *np;
      while (cap < d->n + extra)
         cap <<= 1;
      np = (uint8_t *)realloc(d->p, cap);
      if (!np)
         return -1;
      d->p = np;
      d->cap = cap;
   }
   return 0;
}

static int db_append_bytes(DynBuf *d, const uint8_t *src, size_t n)
{
   if (db_reserve(d, n))
      return -1;
   memcpy(d->p + d->n, src, n);
   d->n += n;
   return 0;
}

static int db_append_byte(DynBuf *d, uint8_t v)
{
   if (db_reserve(d, 1))
      return -1;
   d->p[d->n++] = v;
   return 0;
}

/* Append `len` bytes copied from `dist` bytes back; byte-at-a-time copy
 * gives the required overlapping-copy semantics for LZ matches. */
static int db_append_match(DynBuf *d, size_t dist, size_t len)
{
   size_t i;
   if (dist == 0 || dist > d->n)
      return -1;
   if (db_reserve(d, len))
      return -1;
   for (i = 0; i < len; ++i)
      d->p[d->n] = d->p[d->n - dist], ++d->n;
   return 0;
}

#define J_HUFF_MAXBITS 15

typedef struct {
   int count[J_HUFF_MAXBITS + 1];
   int symbol[288];
} Huffman;

/* Build the canonical decode tables (algorithm after puff.c, RFC1951). */
static int huff_build(Huffman *h, const uint8_t *lengths, int n)
{
   short offsets[J_HUFF_MAXBITS + 2];
   int len, sym;
   int left;
   for (len = 0; len <= J_HUFF_MAXBITS; ++len)
      h->count[len] = 0;
   for (sym = 0; sym < n; ++sym) {
      if (lengths[sym] > J_HUFF_MAXBITS)
         return -1;
      ++h->count[lengths[sym]];
   }
   h->count[0] = 0; /* zero-length codes are not symbols */
   left = 1;
   for (len = 1; len <= J_HUFF_MAXBITS; ++len) {
      left <<= 1;
      left -= h->count[len];
      if (left < 0)
         return -1; /* over-subscribed code space */
   }
   offsets[1] = 0;
   for (len = 1; len < J_HUFF_MAXBITS; ++len)
      offsets[len + 1] = (short)(offsets[len] + h->count[len]);
   for (sym = 0; sym < n; ++sym)
      if (lengths[sym] != 0)
         h->symbol[offsets[lengths[sym]]++] = sym;
   return 0;
}

/* Decode one symbol; Huffman codes are transmitted MSB-first even though
 * the surrounding bit packing is LSB-first. */
static int huff_decode(BitReader *b, const Huffman *h)
{
   int len, code = 0, first = 0, index = 0;
   for (len = 1; len <= J_HUFF_MAXBITS; ++len) {
      int bit = br_bit(b);
      int cnt;
      if (bit < 0)
         return -1;
      code |= bit;
      cnt = h->count[len];
      if (code - cnt < first)
         return h->symbol[index + (code - first)];
      index += cnt;
      first += cnt;
      first <<= 1;
      code <<= 1;
   }
   return -1;
}

typedef struct {
   int ok;
   const char *err;
   size_t out_len;
   size_t in_used;   /* input bytes fetched from the deflate payload */
   int block_count;
   int type_count[3]; /* BTYPE 0 stored, 1 fixed, 2 dynamic */
   int final_blocks;
} InflateInfo;

static const int LEN_BASE[29] = {
   3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,
   35,43,51,59,67,83,99,115,131,163,195,227,258
};
static const int LEN_EXTRA[29] = {
   0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,
   3,3,3,3,4,4,4,4,5,5,5,5,0
};
static const int DIST_BASE[30] = {
   1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,
   257,385,513,769,1025,1537,2049,3073,4097,6145,
   8193,12289,16385,24577
};
static const int DIST_EXTRA[30] = {
   0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,
   7,7,8,8,9,9,10,10,11,11,12,12,13,13
};
static const uint8_t CL_ORDER[19] = {
   16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
};

static int inflate_run(const uint8_t *src, size_t srclen, DynBuf *out,
                       InflateInfo *info)
{
   BitReader br;
   memset(info, 0, sizeof(*info));
   br_init(&br, src, srclen);

   for (;;) {
      int bfinal = br_bit(&br);
      int btype;
      Huffman lit_huff, dist_huff, cl_huff;
      uint8_t ll[288];
      uint8_t dl[32];

      if (bfinal < 0) { info->err = "truncated block header"; goto fail; }
      btype = (int)br_bits(&br, 2);
      if (btype == 0 && br.err) { info->err = "truncated block header"; goto fail; }
      if (btype < 0 || btype > 2) { info->err = "reserved/invalid BTYPE"; goto fail; }
      ++info->block_count;
      ++info->type_count[btype];

      if (btype == 0) {
         /* Stored (uncompressed) block: byte-aligned LEN/NLEN then data. */
         unsigned block_len, nlen;
         br_align(&br);
         block_len = br_bits(&br, 16);
         nlen = br_bits(&br, 16);
         if (br.err) { info->err = "truncated stored block header"; goto fail; }
         if ((block_len ^ 0xFFFFu) != nlen) {
            info->err = "stored block LEN/NLEN complement mismatch";
            goto fail;
         }
         if (br.pos + (size_t)block_len > br.n) {
            info->err = "stored block data overruns deflate stream";
            goto fail;
         }
         if (db_append_bytes(out, br.p + br.pos, block_len)) {
            info->err = "out of memory while inflating";
            goto fail;
         }
         br.pos += block_len;
      } else {
         int i;
         if (btype == 1) {
            /* Fixed Huffman literal/length and distance tables. */
            for (i = 0; i < 144; ++i) ll[i] = 8;
            for (i = 144; i < 256; ++i) ll[i] = 9;
            for (i = 256; i < 280; ++i) ll[i] = 7;
            for (i = 280; i < 288; ++i) ll[i] = 8;
            for (i = 0; i < 32; ++i) dl[i] = 5;
            if (huff_build(&lit_huff, ll, 288) != 0
                || huff_build(&dist_huff, dl, 32) != 0) {
               info->err = "fixed Huffman table construction failed";
               goto fail;
            }
         } else {
            /* Dynamic Huffman block: decode the code-length alphabet and
             * then the literal/length + distance code lengths. */
            unsigned hlit = br_bits(&br, 5) + 257u;
            unsigned hdist = br_bits(&br, 5) + 1u;
            unsigned hclen = br_bits(&br, 4) + 4u;
            uint8_t cl_len[19];
            uint8_t all_len[318];
            unsigned total = hlit + hdist;
            unsigned pos = 0;
            for (i = 0; i < 19; ++i) cl_len[i] = 0;
            for (i = 0; i < (int)hclen; ++i)
               cl_len[CL_ORDER[i]] = (uint8_t)br_bits(&br, 3);
            if (br.err || huff_build(&cl_huff, cl_len, 19) != 0) {
               info->err = "bad code-length Huffman table";
               goto fail;
            }
            while (pos < total) {
               int sym = huff_decode(&br, &cl_huff);
               if (sym < 0) { info->err = "truncated code-length run"; goto fail; }
               if (sym < 16) {
                  if (pos >= total) { info->err = "code-length overrun"; goto fail; }
                  all_len[pos++] = (uint8_t)sym;
               } else if (sym == 16) {
                  unsigned rep = 3u + br_bits(&br, 2);
                  uint8_t prev;
                  if (br.err || pos == 0 || pos + rep > total) {
                     info->err = "bad code-length repeat (16)"; goto fail;
                  }
                  prev = all_len[pos - 1];
                  while (rep--) all_len[pos++] = prev;
               } else if (sym == 17) {
                  unsigned rep = 3u + br_bits(&br, 3);
                  if (br.err || pos + rep > total) {
                     info->err = "bad code-length zero run (17)"; goto fail;
                  }
                  while (rep--) all_len[pos++] = 0;
               } else { /* sym == 18 */
                  unsigned rep = 11u + br_bits(&br, 7);
                  if (br.err || pos + rep > total) {
                     info->err = "bad code-length zero run (18)"; goto fail;
                  }
                  while (rep--) all_len[pos++] = 0;
               }
            }
            if (hlit > 288 || hdist > 32) {
               info->err = "dynamic alphabet too large";
               goto fail;
            }
            memcpy(ll, all_len, hlit);
            memcpy(dl, all_len + hlit, hdist);
            if (huff_build(&lit_huff, ll, (int)hlit) != 0
                || huff_build(&dist_huff, dl, (int)hdist) != 0) {
               info->err = "dynamic Huffman table construction failed";
               goto fail;
            }
         }

         for (;;) {
            int sym = huff_decode(&br, &lit_huff);
            if (sym < 0) { info->err = "bad literal/length code"; goto fail; }
            if (sym == 256)
               break; /* end of block */
            if (sym < 256) {
               if (db_append_byte(out, (uint8_t)sym)) {
                  info->err = "out of memory while inflating";
                  goto fail;
               }
            } else {
               int li = sym - 257;
               int dsym;
               unsigned length, distv;
               if (li < 0 || li >= 29) {
                  info->err = "invalid length code";
                  goto fail;
               }
               length = (unsigned)LEN_BASE[li] + br_bits(&br, LEN_EXTRA[li]);
               dsym = huff_decode(&br, &dist_huff);
               if (dsym < 0 || dsym >= 30) {
                  info->err = "invalid distance code";
                  goto fail;
               }
               distv = (unsigned)DIST_BASE[dsym]
                     + br_bits(&br, DIST_EXTRA[dsym]);
               if (br.err || distv == 0 || distv > out->n) {
                  info->err = "invalid distance (beyond output start)";
                  goto fail;
               }
               if (db_append_match(out, (size_t)distv, (size_t)length)) {
                  info->err = "out of memory while inflating";
                  goto fail;
               }
            }
         }
      }

      if (bfinal) {
         ++info->final_blocks;
         break;
      }
   }

   info->ok = 1;
   info->out_len = out->n;
   info->in_used = br.pos;
   return 0;

fail:
   info->ok = 0;
   info->out_len = out->n;
   info->in_used = br.pos;
   return -1;
}

/* ----------------------------------------------------------------------- */
/* Independent PNG container parser (chunk framing + CRC + IHDR contract)    */
/* ----------------------------------------------------------------------- */

typedef struct {
   uint32_t width;
   uint32_t height;
   uint8_t bit_depth;
   uint8_t color_type;
   uint8_t compression_method;
   uint8_t filter_method;
   uint8_t interlace_method;
   int chunk_count;
   int idat_count;
   int saw_iend;
   char sequence[200]; /* comma-separated chunk type sequence */
} PngInfo;

static void seq_append(char *seq, size_t cap, const char *tag)
{
   size_t used = strlen(seq);
   if (used > 0 && used + 2 < cap) {
      seq[used++] = ',';
      seq[used] = 0;
   }
   if (used + 4 < cap) {
      memcpy(seq + used, tag, 4);
      seq[used + 4] = 0;
   }
}

/* Walk the whole file as PNG chunks.  Every chunk's CRC-32 over its type
 * and data is verified, all bounds are checked and the chunk ordering
 * rules relevant to a writer output are enforced.  Concatenated IDAT
 * payloads are collected into `idat`. */
static int png_parse(const uint8_t *b, size_t n, PngInfo *pi, DynBuf *idat,
                     char *err, size_t errn)
{
   static const uint8_t signature[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
   size_t off = 8;
   int first_chunk = 1;

   err[0] = 0;
   if (n < 8 || memcmp(b, signature, 8) != 0) {
      snprintf(err, errn, "missing PNG signature");
      return -1;
   }
   memset(pi, 0, sizeof(*pi));

   while (off < n) {
      uint32_t length, crc_stored, crc_calc;
      const uint8_t *type;
      const uint8_t *data;
      char tag[5];
      if (n - off < 12) {
         snprintf(err, errn, "truncated chunk header at offset %zu", off);
         return -1;
      }
      length = read_be32(b + off);
      type = b + off + 4;
      data = b + off + 8;
      if ((uint64_t)length > (uint64_t)(n - off - 12)) {
         snprintf(err, errn, "chunk '%.4s' length %u exceeds remaining file",
                  type, length);
         return -1;
      }
      crc_stored = read_be32(b + off + 8 + length);
      crc_calc = j_crc32(b + off + 4, (size_t)4 + length);
      if (crc_stored != crc_calc) {
         snprintf(err, errn, "CRC-32 mismatch in chunk '%.4s'", type);
         return -1;
      }
      memcpy(tag, type, 4);
      tag[4] = 0;
      seq_append(pi->sequence, sizeof(pi->sequence), tag);
      ++pi->chunk_count;

      if (first_chunk && memcmp(type, "IHDR", 4) != 0) {
         snprintf(err, errn, "first chunk is '%.4s', expected IHDR", type);
         return -1;
      }
      first_chunk = 0;

      if (memcmp(type, "IHDR", 4) == 0) {
         if (length != 13) {
            snprintf(err, errn, "IHDR data length is %u, expected 13", length);
            return -1;
         }
         pi->width = read_be32(data);
         pi->height = read_be32(data + 4);
         pi->bit_depth = data[8];
         pi->color_type = data[9];
         pi->compression_method = data[10];
         pi->filter_method = data[11];
         pi->interlace_method = data[12];
         if (pi->width == 0 || pi->height == 0) {
            snprintf(err, errn, "IHDR declares zero dimensions");
            return -1;
         }
      } else if (memcmp(type, "IDAT", 4) == 0) {
         ++pi->idat_count;
         if (db_append_bytes(idat, data, length)) {
            snprintf(err, errn, "out of memory collecting IDAT");
            return -1;
         }
      } else if (memcmp(type, "IEND", 4) == 0) {
         if (length != 0) {
            snprintf(err, errn, "IEND must have empty data");
            return -1;
         }
         pi->saw_iend = 1;
         off += 12 + length;
         if (off != n) {
            snprintf(err, errn, "%zu trailing byte(s) after IEND", n - off);
            return -1;
         }
         break;
      }
      off += 12 + length;
   }

   if (!pi->saw_iend) {
      snprintf(err, errn, "file has no IEND chunk");
      return -1;
   }
   return 0;
}

/* Validate the zlib wrapper (RFC 1950), inflate the DEFLATE payload with
 * the independent decoder and verify the Adler-32 trailer.  Also reports
 * whether the deflate payload consumes exactly the bytes between the
 * 2-byte header and the 4-byte checksum (stream organization). */
static int png_decode_idat(const PngInfo *pi, const DynBuf *idat,
                           DynBuf *filtered, InflateInfo *ii,
                           char *err, size_t errn)
{
   size_t zl = idat->n;
   uint8_t cmf, flg;
   uint32_t adler_stored, adler_calc;

   err[0] = 0;
   if (zl < 6) {
      snprintf(err, errn, "IDAT payload too short for a zlib stream (%zu)", zl);
      return -1;
   }
   cmf = idat->p[0];
   flg = idat->p[1];
   if ((cmf & 0x0F) != 8) {
      snprintf(err, errn, "zlib CM=%u is not DEFLATE (CM must be 8)",
               cmf & 0x0F);
      return -1;
   }
   if ((cmf >> 4) > 7) {
      snprintf(err, errn, "zlib CINFO=%u implies a window larger than 32K",
               cmf >> 4);
      return -1;
   }
   if (((uint32_t)cmf * 256u + (uint32_t)flg) % 31u != 0) {
      snprintf(err, errn, "zlib FCHECK invalid: (CMF,FLG)=%02x%02x not "
                          "divisible by 31", cmf, flg);
      return -1;
   }
   if (flg & 0x20) {
      snprintf(err, errn, "zlib FDICT set; preset dictionary unsupported");
      return -1;
   }

   if (inflate_run(idat->p + 2, zl - 6, filtered, ii) != 0) {
      snprintf(err, errn, "DEFLATE decode failed: %s",
               ii->err ? ii->err : "unknown");
      return -1;
   }

   adler_stored = read_be32(idat->p + zl - 4);
   adler_calc = j_adler32(filtered->p, filtered->n);
   if (adler_stored != adler_calc) {
      snprintf(err, errn, "Adler-32 trailer mismatch: stored %08x computed "
                          "%08x", adler_stored, adler_calc);
      return -1;
   }
   if (ii->in_used != zl - 6) {
      snprintf(err, errn, "DEFLATE stream used %zu bytes but zlib payload "
                          "has %zu bytes before Adler trailer",
               ii->in_used, zl - 6);
      return -1;
   }
   (void)pi;
   return 0;
}

/* ----------------------------------------------------------------------- */
/* PNG scanline unfiltering (RFC 2083 section 6)                            */
/* ----------------------------------------------------------------------- */

static uint8_t paeth_predictor(int a, int b, int c)
{
   int p = a + b - c;
   int pa = p - a; if (pa < 0) pa = -pa;
   int pb = p - b; if (pb < 0) pb = -pb;
   int pc = p - c; if (pc < 0) pc = -pc;
   if (pa <= pb && pa <= pc) return (uint8_t)a;
   if (pb <= pc) return (uint8_t)b;
   return (uint8_t)c;
}

/* Reconstruct tightly packed 8-bit pixels (bpp == comp for the writer's
 * output) from the filtered byte stream.  Arithmetic is byte-modulo-256
 * as required by the PNG spec.  Returns -1 if a row carries an illegal
 * filter type. */
static int png_unfilter(const uint8_t *raw, int width, int height, int bpp,
                        uint8_t *out)
{
   size_t row_bytes = (size_t)width * (size_t)bpp;
   const uint8_t *src = raw;
   int y;
   for (y = 0; y < height; ++y) {
      int filter = *src++;
      uint8_t *dst = out + (size_t)y * row_bytes;
      const uint8_t *prev = (y > 0) ? out + (size_t)(y - 1) * row_bytes : NULL;
      size_t i;
      for (i = 0; i < row_bytes; ++i) {
         uint8_t x = *src++;
         uint8_t left = (i >= (size_t)bpp) ? dst[i - bpp] : 0;
         uint8_t up = prev ? prev[i] : 0;
         uint8_t up_left = (prev && i >= (size_t)bpp) ? prev[i - bpp] : 0;
         switch (filter) {
            case 0: /* None */
               dst[i] = x;
               break;
            case 1: /* Sub */
               dst[i] = (uint8_t)(x + left);
               break;
            case 2: /* Up */
               dst[i] = (uint8_t)(x + up);
               break;
            case 3: /* Average */
               dst[i] = (uint8_t)(x + (uint8_t)(((unsigned)left
                                               + (unsigned)up) >> 1));
               break;
            case 4: /* Paeth */
               dst[i] = (uint8_t)(x + paeth_predictor(left, up, up_left));
               break;
            default:
               return -1;
         }
      }
   }
   return 0;
}

/* Locate a chunk by type; returns 0 and fills offsets when found. */
static int find_chunk(const uint8_t *b, size_t n, const char type[4],
                      size_t *data_off, size_t *data_len, size_t *crc_off,
                      size_t *start_off)
{
   size_t off = 8;
   while (off + 12 <= n) {
      uint32_t length = read_be32(b + off);
      if ((uint64_t)length > (uint64_t)(n - off - 12))
         return -1;
      if (memcmp(b + off + 4, type, 4) == 0) {
         if (data_off)  *data_off = off + 8;
         if (data_len)  *data_len = (size_t)length;
         if (crc_off)   *crc_off = off + 8 + length;
         if (start_off) *start_off = off;
         return 0;
      }
      off += 12 + length;
   }
   return -1;
}

/* Recompute and write the CRC of a chunk whose length field sits at
 * `chunk_start` (used by the tamper tests after mutating chunk data). */
static void rewrite_chunk_crc(uint8_t *b, size_t chunk_start)
{
   uint32_t length = read_be32(b + chunk_start);
   uint32_t crc = j_crc32(b + chunk_start + 4, (size_t)4 + length);
   size_t crc_pos = chunk_start + 8 + length;
   b[crc_pos + 0] = (uint8_t)(crc >> 24);
   b[crc_pos + 1] = (uint8_t)(crc >> 16);
   b[crc_pos + 2] = (uint8_t)(crc >> 8);
   b[crc_pos + 3] = (uint8_t)crc;
}

/* ----------------------------------------------------------------------- */
/* One full contract case: write -> independent judge -> pixel comparison   */
/* -> library reader -> API path checks -> determinism -> dump              */
/* ----------------------------------------------------------------------- */

typedef struct {
   uint8_t *p;
   size_t n, cap;
} CbBuffer;

static void cb_collect(void *context, void *data, int size)
{
   CbBuffer *cb = (CbBuffer *)context;
   if (cb->n + (size_t)size > cb->cap) {
      size_t cap = cb->cap ? cb->cap : 4096;
      uint8_t *np;
      while (cap < cb->n + (size_t)size)
         cap <<= 1;
      np = (uint8_t *)realloc(cb->p, cap);
      if (!np)
         return; /* callback data would be lost; the length check catches it */
      cb->p = np;
      cb->cap = cap;
   }
   memcpy(cb->p + cb->n, data, (size_t)size);
   cb->n += (size_t)size;
}

static int run_case(const Case *c)
{
   int failures_before = g_failures;
   char msg[320];
   size_t src_size = 0;
   uint8_t *src = build_source(c, &src_size);
   int stride = case_stride(c);
   int pnglen = 0;
   unsigned char *png;
   CbBuffer cb = { 0, 0, 0 };
   int cb_ok;
   char *tmp_path;
   size_t file_len = 0;
   uint8_t *file_bytes = NULL;
   int pnglen2 = 0;
   unsigned char *png2 = NULL;
   PngInfo pi;
   DynBuf idat = { 0, 0, 0 };
   char err[256];
   int parsed = 0;

   CHECK_MSG(src != NULL, "source raster allocation failed");
   if (!src) {
      printf("    %-56s FAIL (source allocation)\n", c->name);
      return g_failures - failures_before;
   }

   /* Configure the compression/filter/orientation strategy under test.
    * Every case sets all three globals explicitly, so no order-dependent
    * state can leak between cases. */
   stbi_write_png_compression_level = c->level;
   stbi_write_force_png_filter = c->force_filter;
   stbi_flip_vertically_on_write(c->flip);

   png = stbi_write_png_to_mem(src, (ptrdiff_t)stride, c->w, c->h,
                               c->comp, &pnglen);
   CHECK_MSG(png != NULL, "stbi_write_png_to_mem returned NULL");
   CHECK_MSG(pnglen > 0 && pnglen < (1 << 28), "implausible PNG length");
   if (!png)
      goto cleanup;

   /* The callback writer must deliver the exact same byte stream. */
   cb_ok = stbi_write_png_to_func(cb_collect, &cb, c->w, c->h, c->comp,
                                  src, (ptrdiff_t)stride);
   CHECK_MSG(cb_ok != 0, "stbi_write_png_to_func returned 0");
   CHECK_MSG(cb.n == (size_t)pnglen, "callback stream length differs from "
                                     "stbi_write_png_to_mem");
   if (cb.n == (size_t)pnglen)
      CHECK_MSG(memcmp(cb.p, png, (size_t)pnglen) == 0,
                "callback stream bytes differ from to_mem output");

   /* The stdio file writer must persist the exact same bytes.  tmpnam is
    * standard C and the file is removed immediately; no randomness or
    * clock participates in any assertion. */
   tmp_path = tmpnam(NULL);
   if (tmp_path) {
      int file_ok = stbi_write_png(tmp_path, c->w, c->h, c->comp, src,
                                   (ptrdiff_t)stride);
      CHECK_MSG(file_ok != 0, "stbi_write_png (file) returned 0");
      if (file_ok) {
         file_bytes = read_file_all(tmp_path, &file_len);
         CHECK_MSG(file_bytes != NULL, "could not read back written PNG file");
         if (file_bytes) {
            CHECK_MSG(file_len == (size_t)pnglen,
                      "written file length differs from in-memory PNG");
            if (file_len == (size_t)pnglen)
               CHECK_MSG(memcmp(file_bytes, png, (size_t)pnglen) == 0,
                         "written file bytes differ from in-memory PNG");
         }
      }
      remove(tmp_path);
   }

   /* Re-running the identical configuration must be byte-for-byte
    * deterministic (no time/random/ASLR-dependent encoding). */
   png2 = stbi_write_png_to_mem(src, (ptrdiff_t)stride, c->w, c->h,
                                c->comp, &pnglen2);
   CHECK_MSG(png2 != NULL, "second stbi_write_png_to_mem returned NULL");
   if (png2) {
      CHECK_MSG(pnglen2 == pnglen, "repeat write changed length");
      if (pnglen2 == pnglen)
         CHECK_MSG(memcmp(png2, png, (size_t)pnglen) == 0,
                   "repeat write produced different bytes (non-deterministic)");
   }

   /* ---- Independent format adjudication -------------------------------- */
   if (png_parse(png, (size_t)pnglen, &pi, &idat, err, sizeof(err)) != 0) {
      snprintf(msg, sizeof(msg), "independent PNG parse rejected output: %s",
               err);
      CHECK_MSG(0, msg);
   } else {
      parsed = 1;
      snprintf(msg, sizeof(msg), "IHDR width %u != case width %d",
               pi.width, c->w);
      CHECK_MSG(pi.width == (uint32_t)c->w, msg);
      snprintf(msg, sizeof(msg), "IHDR height %u != case height %d",
               pi.height, c->h);
      CHECK_MSG(pi.height == (uint32_t)c->h, msg);
      CHECK_MSG(pi.bit_depth == 8, "IHDR bit depth must be 8");
      {
         int want_ct = png_color_type_for_comp(c->comp);
         snprintf(msg, sizeof(msg), "IHDR color type %u != expected %d "
                                     "for comp=%d", pi.color_type, want_ct,
                  c->comp);
         CHECK_MSG((int)pi.color_type == want_ct, msg);
      }
      CHECK_MSG(pi.compression_method == 0, "PNG compression method must be 0");
      CHECK_MSG(pi.filter_method == 0, "PNG filter method must be 0");
      CHECK_MSG(pi.interlace_method == 0, "writer must not interlace");
      CHECK_MSG(pi.idat_count == 1, "writer must emit exactly one IDAT chunk");
      CHECK_MSG(strcmp(pi.sequence, "IHDR,IDAT,IEND") == 0,
                "chunk sequence must be exactly IHDR,IDAT,IEND");

      {
         DynBuf filtered = { 0, 0, 0 };
         InflateInfo ii;
         char zerr[256];
         if (png_decode_idat(&pi, &idat, &filtered, &ii, zerr,
                             sizeof(zerr)) != 0) {
            snprintf(msg, sizeof(msg), "zlib/deflate contract failed: %s",
                     zerr);
            CHECK_MSG(0, msg);
         } else {
            size_t want_raw = (size_t)c->h
                             * (1 + (size_t)c->w * (size_t)c->comp);
            snprintf(msg, sizeof(msg),
                     "filtered stream length %zu != %zu "
                     "(h*(1+w*comp))", filtered.n, want_raw);
            CHECK_MSG(filtered.n == want_raw, msg);
            CHECK_MSG(ii.block_count >= 1 && ii.final_blocks == 1,
                      "deflate stream must contain exactly one final block "
                      "chain");
            CHECK_MSG(ii.type_count[0] + ii.type_count[1]
                      + ii.type_count[2] == ii.block_count,
                      "all deflate block types must be valid (0/1/2)");

            {
               size_t pixel_bytes = (size_t)c->w * (size_t)c->h
                                  * (size_t)c->comp;
               uint8_t *recon = (uint8_t *)malloc(pixel_bytes ? pixel_bytes
                                                               : 1);
               if (recon && png_unfilter(filtered.p, c->w, c->h, c->comp,
                                         recon) == 0) {
                  int mismatches = 0;
                  char first[220];
                  int row, x, ch;
                  first[0] = 0;
                  for (row = 0; row < c->h; ++row) {
                     for (x = 0; x < c->w; ++x) {
                        for (ch = 0; ch < c->comp; ++ch) {
                           uint8_t got = recon[((size_t)row * c->w + x)
                                               * c->comp + ch];
                           uint8_t want = expected_png_value(c, row, x, ch);
                           if (got != want) {
                              if (mismatches == 0)
                                 snprintf(first, sizeof(first),
                                          "first mismatch png(r=%d,x=%d,c=%d) "
                                          "got=%02x want=%02x",
                                          row, x, ch, got, want);
                              ++mismatches;
                           }
                        }
                     }
                  }
                  snprintf(msg, sizeof(msg),
                           "independent reconstruction: %d pixel mismatch(es)"
                           " (%s) flip=%d pad=%d kind=%d",
                           mismatches, first, c->flip, c->pad, c->kind);
                  CHECK_MSG(mismatches == 0, msg);

                  /* Forced-filter runs must carry exactly that legal
                   * filter code on every row. */
                  if (c->force_filter >= 0) {
                     const uint8_t *fr = filtered.p;
                     int r;
                     for (r = 0; r < c->h; ++r) {
                        if (fr[0] != c->force_filter) {
                           snprintf(msg, sizeof(msg),
                                    "row %d filter byte is %d but forced %d",
                                    r, fr[0], c->force_filter);
                           CHECK_MSG(0, msg);
                           break;
                        }
                        fr += 1 + (size_t)c->w * c->comp;
                     }
                  }
               } else {
                  CHECK_MSG(0, "png_unfilter rejected a scanline filter byte");
               }
               free(recon);
            }
            free(filtered.p);
         }
         free(idat.p);
         idat.p = NULL;
      }

      /* ---- Library oracle: stb_image must restore the same pixels ------ */
      if (parsed) {
         int lw = 0, lh = 0, lc = 0;
         unsigned char *loaded =
            stbi_load_from_memory(png, pnglen, &lw, &lh, &lc, 0);
         if (!loaded) {
            snprintf(msg, sizeof(msg),
                     "stb_image failed to decode writer output: %s",
                     stbi_failure_reason());
            CHECK_MSG(0, msg);
         } else {
            int dims_ok = (lw == c->w && lh == c->h && lc == c->comp);
            snprintf(msg, sizeof(msg),
                     "stb_image dims/channels %dx%dx%d != %dx%dx%d",
                     lw, lh, lc, c->w, c->h, c->comp);
            CHECK_MSG(dims_ok, msg);
            if (dims_ok) {
               int mismatches = 0;
               char first[220];
               int row, x, ch;
               first[0] = 0;
               for (row = 0; row < c->h; ++row)
                  for (x = 0; x < c->w; ++x)
                     for (ch = 0; ch < c->comp; ++ch) {
                        uint8_t got = loaded[((size_t)row * c->w + x)
                                             * c->comp + ch];
                        uint8_t want = expected_png_value(c, row, x, ch);
                        if (got != want) {
                           if (mismatches == 0)
                              snprintf(first, sizeof(first),
                                        "stb first mismatch r=%d,x=%d,c=%d "
                                        "got=%02x want=%02x",
                                        row, x, ch, got, want);
                           ++mismatches;
                        }
                     }
               snprintf(msg, sizeof(msg),
                        "stb_image roundtrip: %d mismatch(es) (%s)",
                        mismatches, first);
               CHECK_MSG(mismatches == 0, msg);
            }
            stbi_image_free(loaded);
         }
      }

      dump_artifact(c, png, (size_t)pnglen);
   } /* end of successful PNG-adjudication else */

cleanup:
   free(idat.p);
   free(png2);
   free(png);
   free(cb.p);
   free(file_bytes);
   free(src);

   {
      int case_failures = g_failures - failures_before;
      if (case_failures == 0)
         printf("    %-56s ok\n", c->name);
      else
         printf("    %-56s FAIL (%d check(s))\n", c->name, case_failures);
      return case_failures;
   }
}

/* ----------------------------------------------------------------------- */
/* Test groups                                                              */
/* ----------------------------------------------------------------------- */

static void test_channels_and_orientation(void)
{
   struct row { int comp, pad, flip; const char *tag; } rows[] = {
      { 1,  0, 0, "gray_7x5_tight"        },
      { 1,  3, 1, "gray_7x5_pad3_flip"   },
      { 2,  0, 0, "ga_7x5_tight"          },
      { 2,  2, 1, "ga_7x5_pad2_flip"      },
      { 3,  1, 0, "rgb_7x5_pad1"          },
      { 3,  0, 1, "rgb_6x5_flip"          },
      { 4,  5, 0, "rgba_7x5_pad5"         },
      { 4,  0, 1, "rgba_8x6_flip"         }
   };
   unsigned i;
   section_begin("channel counts and agreed row orientation");
   for (i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
      char name[128];
      Case c;
      snprintf(name, sizeof(name), "orient_c%d_%s", rows[i].comp,
               rows[i].tag);
      make_case(&c, name, 7, 5, rows[i].comp, PAT_COORD, rows[i].pad,
                rows[i].flip, 8, -1, 0x12345678u);
      run_case(&c);
   }
   {
      Case c;
      make_case(&c, "f6x5_rgb_default", 6, 5, 3, PAT_F6X5, 0, 0, 8, -1, 1);
      run_case(&c);
      make_case(&c, "f6x5_rgb_flipped", 6, 5, 3, PAT_F6X5, 0, 1, 8, -1, 1);
      run_case(&c);
   }
}

static void test_stride_and_padding(void)
{
   static const int pads[] = { 0, 1, 2, 3, 7, 16, 64 };
   unsigned i;
   section_begin("source row stride and inter-row padding are not content");
   for (i = 0; i < sizeof(pads) / sizeof(pads[0]); ++i) {
      char name[128];
      Case c;
      snprintf(name, sizeof(name), "stride_rgb_10x4_pad%d", pads[i]);
      make_case(&c, name, 10, 4, 3, PAT_COORD, pads[i], 0, 8, -1, 42);
      run_case(&c);
   }
   {
      Case c;
      /* pad = -1 requests stride_bytes == 0, which the writer defines as
       * tightly packed rows (width*comp). */
      make_case(&c, "stride_rgb_10x4_stride0", 10, 4, 3, PAT_COORD, -1,
                0, 8, -1, 42);
      run_case(&c);
      make_case(&c, "stride_rgba_3x1_pad100", 3, 1, 4, PAT_COORD, 100,
                0, 8, -1, 7);
      run_case(&c);
      make_case(&c, "stride_ga_9x3_pad11_flip", 9, 3, 2, PAT_COORD, 11,
                1, 8, -1, 99);
      run_case(&c);
   }
}

static void test_all_filters(void)
{
   int comp, ff;
   section_begin("every PNG filter type reconstructs exactly (forced+auto)");
   for (comp = 1; comp <= 4; ++comp) {
      for (ff = 0; ff <= 4; ++ff) {
         char name[128];
         Case c;
         snprintf(name, sizeof(name), "filter_c%d_13x7_ff%d", comp, ff);
         make_case(&c, name, 13, 7, comp, PAT_COORD, 2, 0, 8, ff, 1234);
         run_case(&c);
      }
   }
   /* Width 1: the left reference is always the virtual zero byte and
    * bpp equals comp, exercising first-pixel handling for every filter. */
   for (comp = 1; comp <= 4; ++comp) {
      for (ff = 0; ff <= 4; ++ff) {
         char name[128];
         Case c;
         snprintf(name, sizeof(name), "filter_c%d_1x9_ff%d", comp, ff);
         make_case(&c, name, 1, 9, comp, PAT_COORD, 0, 0, 8, ff, 5678);
         run_case(&c);
      }
   }
   /* On encoded row 0 the writer uses the spec's virtual-zero "above"
    * row even when the source is flipped; force filters 3/4 there with
    * the asymmetric F to cover that mapping end-to-end. */
   for (ff = 0; ff <= 4; ++ff) {
      char name[128];
      Case c;
      snprintf(name, sizeof(name), "filter_f6x5_flip_ff%d", ff);
      make_case(&c, name, 6, 5, 3, PAT_F6X5, 0, 1, 8, ff, 1);
      run_case(&c);
   }
   {
      Case c;
      make_case(&c, "filter_auto_f6x5", 6, 5, 3, PAT_F6X5, 0, 0, 8, -1, 1);
      run_case(&c);
   }
}

static void test_compression_strategy_invariance(void)
{
   struct archetype {
      const char *tag; int w, h, comp, kind, pad; uint32_t seed;
   } arches[] = {
      { "tiny_coord",  2,   2, 3, PAT_COORD,  0, 0x00000001u },
      { "flat_big",   128, 64, 4, PAT_FLAT,   0, 0 },
      { "noise_big",  192, 96, 3, PAT_NOISE,  0, 0x9E3779B9u }
   };
   static const int levels[] = { 0, 5, 8, 9, 10, 99 };
   static const int filters[] = { -1, 0, 1, 2, 3, 4 };
   unsigned a, li, fi;
   section_begin("compression level/filter strategy never changes the image");
   for (a = 0; a < sizeof(arches) / sizeof(arches[0]); ++a) {
      for (li = 0; li < sizeof(levels) / sizeof(levels[0]); ++li) {
         char name[160];
         Case c;
         snprintf(name, sizeof(name), "strategy_%s_lv%d_auto",
                  arches[a].tag, levels[li]);
         make_case(&c, name, arches[a].w, arches[a].h, arches[a].comp,
                   arches[a].kind, arches[a].pad, 0, levels[li], -1,
                   arches[a].seed);
         run_case(&c);
      }
      for (fi = 0; fi < sizeof(filters) / sizeof(filters[0]); ++fi) {
         char name[160];
         Case c;
         snprintf(name, sizeof(name), "strategy_%s_ff%d_lv8",
                  arches[a].tag, filters[fi]);
         make_case(&c, name, arches[a].w, arches[a].h, arches[a].comp,
                   arches[a].kind, arches[a].pad, 0, 8, filters[fi],
                   arches[a].seed);
         run_case(&c);
      }
   }
   {
      Case c;
      make_case(&c, "strategy_noise_extreme_lv99_ff4", 160, 80, 4,
                 PAT_NOISE, 0, 0, 99, 4, 0x11223344u);
      run_case(&c);
      make_case(&c, "strategy_flat_gray_lv0_ff0", 64, 64, 1,
                 PAT_FLAT, 0, 0, 0, 0, 0);
      run_case(&c);
      /* Large incompressible raster forces the stored-block fallback and
       * several 32767-byte stored deflate blocks in the built-in encoder. */
      make_case(&c, "strategy_noise_256x128_multiblock", 256, 128, 3,
                 PAT_NOISE, 0, 0, 9, -1, 0xDEADBEEFu);
      run_case(&c);
   }
}

static void test_sizes_and_compressibility(void)
{
   struct spec {
      const char *name; int w, h, comp, kind, pad; uint32_t seed;
   } rows[] = {
      { "size_1x1_gray",            1,   1, 1, PAT_COORD, 0, 1 },
      { "size_1x1_rgba",            1,   1, 4, PAT_COORD, 0, 1 },
      { "size_1x2_rgb",             1,   2, 3, PAT_COORD, 0, 1 },
      { "size_2x1_ga",              2,   1, 2, PAT_COORD, 1, 1 },
      { "size_3x1_rgb",             3,   1, 3, PAT_COORD, 0, 1 },
      { "size_1x257_gray",          1, 257, 1, PAT_COORD, 0, 7 },
      { "size_257x1_rgb",         257,   1, 3, PAT_COORD, 2, 7 },
      { "size_31x17_rgba",         31,  17, 4, PAT_COORD, 3, 7 },
      { "size_flat_128x64_rgba",  128,  64, 4, PAT_FLAT,  0, 0 },
      { "size_coord_200x128_rgb", 200, 128, 3, PAT_COORD, 0, 42 },
      { "size_noise_200x128_rgb", 200, 128, 3, PAT_NOISE, 0, 0x12345678u },
      { "size_noise_256x128_rgba",256, 128, 4, PAT_NOISE, 0, 0xDEADBEEFu },
      { "size_tall_64x256_gray",   64, 256, 1, PAT_COORD, 0, 9 }
   };
   unsigned i;
   section_begin("dimensions and compressibility regimes");
   for (i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
      Case c;
      make_case(&c, rows[i].name, rows[i].w, rows[i].h, rows[i].comp,
                rows[i].kind, rows[i].pad, 0, 8, -1, rows[i].seed);
      run_case(&c);
   }
}

static void test_api_and_error_contract(void)
{
   unsigned char dummy[64];
   int len = 0;
   unsigned char *ok_png;
   memset(dummy, 0x77, sizeof(dummy));
   section_begin("writer API and invalid-input handling");

   CHECK_MSG(stbi_write_png_to_mem(dummy, 0, 0, 1, 3, &len) == NULL,
             "width 0 must be rejected");
   CHECK_MSG(stbi_write_png_to_mem(dummy, 0, 1, 0, 3, &len) == NULL,
             "height 0 must be rejected");
   CHECK_MSG(stbi_write_png_to_mem(dummy, 0, 1, 1, 0, &len) == NULL,
             "comp 0 must be rejected");
   CHECK_MSG(stbi_write_png_to_mem(dummy, 0, 1, 1, 5, &len) == NULL,
             "comp 5 must be rejected");
   ok_png = stbi_write_png_to_mem(dummy, 3, 1, 1, 3, &len);
   CHECK_MSG(ok_png != NULL && len > 0, "valid 1x1 RGB write must succeed");
   free(ok_png);

   CHECK_MSG(stbi_write_png("/tmp/stb_png_contract_no_such_dir_xyz/out.png",
                            1, 1, 3, dummy, 3) == 0,
             "writing into a missing directory must return 0");
}

static unsigned char *write_case_bytes(const Case *c, int *out_len)
{
   size_t src_size = 0;
   uint8_t *src = build_source(c, &src_size);
   int stride = case_stride(c);
   int len = 0;
   unsigned char *png;
   if (!src)
      return NULL;
   stbi_write_png_compression_level = c->level;
   stbi_write_force_png_filter = c->force_filter;
   stbi_flip_vertically_on_write(c->flip);
   png = stbi_write_png_to_mem(src, (ptrdiff_t)stride, c->w, c->h,
                                c->comp, &len);
   free(src);
   if (out_len)
      *out_len = len;
   return png;
}

/* Prove the independent judge actually has teeth: tampered streams must be
 * rejected at the layer where the format contract catches them. */
static void test_oracle_rejects_tampering(void)
{
   Case c;
   int len = 0;
   unsigned char *png;
   uint8_t *bad;
   char err[256];
   PngInfo pi;
   DynBuf idat = { 0, 0, 0 };
   size_t ihdr_data, ihdr_len, ihdr_crc, ihdr_start;
   size_t idat_data, idat_len, idat_crc, idat_start;

   section_begin("independent validator rejects malformed/tampered output");
   make_case(&c, "oracle_teeth_base", 6, 5, 3, PAT_F6X5, 0, 0, 8, -1, 1);
   png = write_case_bytes(&c, &len);
   CHECK_MSG(png != NULL && len > 0, "base PNG for tamper tests");
   if (!png)
      return;

   /* 1. Bad signature. */
   bad = (uint8_t *)malloc((size_t)len);
   memcpy(bad, png, (size_t)len);
   bad[0] ^= 0xFF;
   CHECK_MSG(png_parse(bad, (size_t)len, &pi, &idat, err, sizeof(err)) != 0,
             "corrupt signature must be rejected");
   free(bad);
   free(idat.p);
   idat.p = NULL; idat.n = idat.cap = 0;

   /* 2. Tampered IHDR CRC byte. */
   memcpy(bad = (uint8_t *)malloc((size_t)len), png, (size_t)len);
   if (find_chunk(bad, (size_t)len, "IHDR", &ihdr_data, &ihdr_len,
                  &ihdr_crc, &ihdr_start) == 0) {
      bad[ihdr_crc] ^= 0xFF;
      CHECK_MSG(png_parse(bad, (size_t)len, &pi, &idat, err, sizeof(err)) != 0,
                "IHDR CRC tamper must be rejected");
   } else {
      CHECK_MSG(0, "could not locate IHDR in base PNG");
   }
   free(bad);
   free(idat.p);
   idat.p = NULL; idat.n = idat.cap = 0;

   /* 3. Truncated file. */
   CHECK_MSG(png_parse(png, (size_t)(len - 3), &pi, &idat, err,
                       sizeof(err)) != 0, "truncated PNG must be rejected");
   free(idat.p);
   idat.p = NULL; idat.n = idat.cap = 0;

   /* 4. Trailing byte after IEND. */
   bad = (uint8_t *)malloc((size_t)len + 1);
   memcpy(bad, png, (size_t)len);
   bad[len] = 0x00;
   CHECK_MSG(png_parse(bad, (size_t)len + 1, &pi, &idat, err,
                       sizeof(err)) != 0, "trailing bytes after IEND must be "
                                          "rejected");
   free(bad);
   free(idat.p);
   idat.p = NULL; idat.n = idat.cap = 0;

   /* 5. Tampered zlib CMF with a recomputed chunk CRC: the PNG layer is
    * valid but the zlib format contract must reject it. */
   bad = (uint8_t *)malloc((size_t)len);
   memcpy(bad, png, (size_t)len);
   if (find_chunk(bad, (size_t)len, "IDAT", &idat_data, &idat_len,
                  &idat_crc, &idat_start) == 0) {
      DynBuf idat_collect = { 0, 0, 0 };
      InflateInfo ii;
      bad[idat_data] ^= 0x01; /* CMF: CM nibble 8 -> 9 */
      rewrite_chunk_crc(bad, idat_start);
      if (png_parse(bad, (size_t)len, &pi, &idat_collect, err,
                    sizeof(err)) == 0) {
         DynBuf filtered = { 0, 0, 0 };
         char zerr[256];
         CHECK_MSG(png_decode_idat(&pi, &idat_collect, &filtered, &ii, zerr,
                                   sizeof(zerr)) != 0,
                   "bad zlib CMF must be rejected at zlib layer");
         free(filtered.p);
      } else {
         CHECK_MSG(0, "recomputed-CRC CMF tamper should pass PNG framing");
      }
      free(idat_collect.p);
   } else {
      CHECK_MSG(0, "could not locate IDAT in base PNG");
   }
   free(bad);

   /* 6. Tampered Adler-32 trailer with recomputed CRC. */
   bad = (uint8_t *)malloc((size_t)len);
   memcpy(bad, png, (size_t)len);
   if (find_chunk(bad, (size_t)len, "IDAT", &idat_data, &idat_len,
                  &idat_crc, &idat_start) == 0 && idat_len >= 6) {
      DynBuf idat_collect = { 0, 0, 0 };
      InflateInfo ii;
      bad[idat_data + idat_len - 1] ^= 0xFF; /* last Adler byte */
      rewrite_chunk_crc(bad, idat_start);
      if (png_parse(bad, (size_t)len, &pi, &idat_collect, err,
                    sizeof(err)) == 0) {
         DynBuf filtered = { 0, 0, 0 };
         char zerr[256];
         CHECK_MSG(png_decode_idat(&pi, &idat_collect, &filtered, &ii, zerr,
                                   sizeof(zerr)) != 0,
                   "corrupt Adler-32 trailer must be rejected");
         free(filtered.p);
      } else {
         CHECK_MSG(0, "recomputed-CRC adler tamper should pass PNG framing");
      }
      free(idat_collect.p);
   }
   free(bad);

   /* 7. Corrupt a deflate payload byte with recomputed CRC: integrity
    * (inflate failure or Adler mismatch) must catch it. */
   bad = (uint8_t *)malloc((size_t)len);
   memcpy(bad, png, (size_t)len);
   if (find_chunk(bad, (size_t)len, "IDAT", &idat_data, &idat_len,
                  &idat_crc, &idat_start) == 0 && idat_len > 10) {
      DynBuf idat_collect = { 0, 0, 0 };
      InflateInfo ii;
      bad[idat_data + 2 + 4] ^= 0x5A; /* inside deflate payload */
      rewrite_chunk_crc(bad, idat_start);
      if (png_parse(bad, (size_t)len, &pi, &idat_collect, err,
                    sizeof(err)) == 0) {
         DynBuf filtered = { 0, 0, 0 };
         char zerr[256];
         CHECK_MSG(png_decode_idat(&pi, &idat_collect, &filtered, &ii, zerr,
                                   sizeof(zerr)) != 0,
                   "corrupt deflate payload must fail decode/checksum");
         free(filtered.p);
      } else {
         CHECK_MSG(0, "recomputed-CRC payload tamper should pass PNG framing");
      }
      free(idat_collect.p);
   }
   free(bad);

   /* 8. The unfilter itself must reject illegal filter codes. */
   {
      const uint8_t bogus_raw[] = { 9, 1, 2, 3, 4, 5, 6 }; /* filter 9 */
      uint8_t out[6];
      CHECK_MSG(png_unfilter(bogus_raw, 2, 1, 3, out) != 0,
                "filter type 9 must be rejected");
   }

   free(png);
}

int main(int argc, char **argv)
{
   if (argc >= 2) {
      char manifest_path[700];
      g_dump_dir = argv[1];
      snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.tsv",
               g_dump_dir);
      g_manifest = fopen(manifest_path, "w");
      if (!g_manifest)
         printf("(note: cannot open manifest at %s; artifacts still dumped)\n",
                manifest_path);
   }

   printf("PNG write lossless contract suite - stb_image_write");
   if (g_dump_dir)
      printf("\ndumping artifacts + manifest to %s", g_dump_dir);
   printf("\n");

   test_channels_and_orientation();
   test_stride_and_padding();
   test_all_filters();
   test_compression_strategy_invariance();
   test_sizes_and_compressibility();
   test_api_and_error_contract();
   test_oracle_rejects_tampering();

   if (g_manifest)
      fclose(g_manifest);

   printf("\n============================================================\n");
   printf("checks executed: %d, failures: %d\n", g_checks, g_failures);
   if (g_failures == 0)
      printf("RESULT: PASS - PNG write contract verified against PNG/zlib "
             "spec and original pixels\n");
   else
      printf("RESULT: FAIL\n");
   return g_failures ? 1 : 0;
}


