/*
 * nghttp2
 *
 * Copyright (c) 2026 nghttp2 contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
 * LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#include "nghttp2_hpack_huffman.h"

#include <string.h>
#include <assert.h>
#include <stdio.h>

#include "nghttp2_net.h"

size_t nghttp2_hpack_huffman_encode_count(const uint8_t *src, size_t len) {
  size_t i;
  size_t nbits = 0;

  for (i = 0; i < len; ++i) {
    nbits += hpack_huffman_sym_table[src[i]].nbits;
  }
  /* pad the prefix of EOS (256) */
  return (nbits + 7) / 8;
}

uint8_t *nghttp2_hpack_huffman_encode(uint8_t *dest, const uint8_t *src,
                                      size_t srclen) {
  const nghttp2_hpack_huffman_sym *sym;
  const uint8_t *end = src + srclen;
  uint64_t code = 0;
  size_t nbits = 0;
  uint32_t x;

  for (; src != end;) {
    sym = &hpack_huffman_sym_table[*src++];
    code |= (uint64_t)sym->code << (32 - nbits);
    nbits += sym->nbits;
    if (nbits < 32) {
      continue;
    }
    x = nghttp2_htonl((uint32_t)(code >> 32));
    memcpy(dest, &x, 4);
    dest += 4;
    code <<= 32;
    nbits -= 32;
  }

  for (; nbits >= 8;) {
    *dest++ = (uint8_t)(code >> 56);
    code <<= 8;
    nbits -= 8;
  }

  if (nbits) {
    *dest++ = (uint8_t)((uint8_t)(code >> 56) | ((1 << (8 - nbits)) - 1));
  }

  return dest;
}

void nghttp2_hpack_huffman_decode_context_init(
  nghttp2_hpack_huffman_decode_context *ctx) {
  *ctx = (nghttp2_hpack_huffman_decode_context){
    .flags = NGHTTP2_HPACK_HUFFMAN_FLAG_ACCEPTED,
  };
}

static nghttp2_ssize
hpack_huffman_decode_fsm(nghttp2_hpack_huffman_decode_context *ctx,
                         uint8_t *dest, const uint8_t *src, const uint8_t *end,
                         int fin) {
  uint8_t *p = dest;
  nghttp2_hpack_huffman_decode_node t = {
    .fstate = ctx->fstate,
    .flags = ctx->flags,
  };
  uint8_t c;

  /* We use the decoding algorithm described in
      - https://ics.uci.edu/~dan/pubs/Prefix.pdf
      - https://github.com/nghttp2/nghttp2/files/15141264/Prefix.pdf */
  for (; src != end;) {
    c = *src++;
    t = hpack_huffman_decode_table[t.fstate][c >> 4];
    if (t.flags & NGHTTP2_HPACK_HUFFMAN_FLAG_SYM) {
      *p++ = t.sym;
    }

    t = hpack_huffman_decode_table[t.fstate][c & 0xFU];
    if (t.flags & NGHTTP2_HPACK_HUFFMAN_FLAG_SYM) {
      *p++ = t.sym;
    }
  }

  ctx->fstate = t.fstate;
  ctx->flags = t.flags;

  if (fin && !(ctx->flags & NGHTTP2_HPACK_HUFFMAN_FLAG_ACCEPTED)) {
    return NGHTTP2_ERR_HPACK_FATAL;
  }

  return p - dest;
}

int nghttp2_hpack_huffman_decode_failure_state(
  const nghttp2_hpack_huffman_decode_context *ctx) {
  return ctx->fstate == 0x100U;
}

static uint64_t load_uint64be(const uint8_t *src) {
  uint64_t dest;

  memcpy(&dest, src, sizeof(dest));

  return nghttp2_ntohl64(dest);
}

static size_t hpack_huffman_twlv_decode_long(uint32_t bits, uint8_t *psym) {
  size_t i;
  const nghttp2_hpack_huffman_twlv_long_code *l;

  for (i = 0; i < 14; ++i) {
    l = &hpack_huffman_twlv_long_code_table[i];

    if (bits <= l->limit) {
      *psym = hpack_huffman_twlv_long_code_syms[l->idx + ((bits - l->base) >>
                                                          (32 - l->nbits))];
      return l->nbits;
    }
  }

  /* EOS */
  return 0;
}

nghttp2_ssize
nghttp2_hpack_huffman_decode(nghttp2_hpack_huffman_decode_context *ctx,
                             uint8_t *dest, const uint8_t *src, size_t srclen,
                             int fin) {
  uint64_t bits;
  size_t nbits;
  size_t i;
  const uint8_t *end = src + srclen;
  const nghttp2_hpack_huffman_twlv_node *ent;
  const nghttp2_hpack_huffman_twlv_seed *seed;
  uint8_t *p = dest;
  uint8_t sym;
  size_t nbread;
  nghttp2_hpack_huffman_decode_node t;
  /* FSM state after r bits, indexed by (1 << r) | bits.  The first
     index is just the filler and not used. */
  static const uint8_t start[] = {
    0, 0, 1, 22, 2, 9, 23, 40, 3, 6, 10, 15, 24, 31, 41, 56,
  };
  uint8_t c, r;
  size_t idx;
  nghttp2_ssize nwrite;

  if (srclen < 8 || ctx->fstate == 0x100U) {
    return hpack_huffman_decode_fsm(ctx, dest, src, end, fin);
  }

  seed = &hpack_huffman_twlv_seed_table[ctx->fstate];
  bits = (uint64_t)seed->code << 32;
  nbits = seed->nbits;

  for (; end - src >= 8;) {
    bits |= load_uint64be(src) >> nbits;
    src += (63 - nbits) >> 3;
    nbits |= 56;

    for (i = 0; i < 4; ++i) {
      ent = &hpack_huffman_twlv_table[bits >> 52];
      if (ent->n == 0) {
        goto long_code;
      }

      memcpy(p, ent->syms, 2);
      p += ent->n;
      bits <<= ent->nbits;
      nbits -= ent->nbits;
    }

    continue;

  long_code:
    if (nbits < 30) {
      continue;
    }

    nbread = hpack_huffman_twlv_decode_long((uint32_t)(bits >> 32), &sym);
    if (nbread == 0) {
      ctx->fstate = 0x100U;
      return NGHTTP2_ERR_HPACK_FATAL;
    }

    *p++ = sym;
    bits <<= nbread;
    nbits -= nbread;
  }

  src -= nbits >> 3;
  nbits &= 7;

  *ctx = (nghttp2_hpack_huffman_decode_context){
    .flags = NGHTTP2_HPACK_HUFFMAN_FLAG_ACCEPTED,
  };

  if (nbits) {
    c = (uint8_t)(src[-1] & ((1U << nbits) - 1));
    r = nbits & 3;
    idx = (1U << r) | (size_t)(c >> (nbits - r));

    ctx->fstate = start[idx];
    /* accepted if all r bits are 1, or r == 0 */
    ctx->flags =
      (idx & (idx + 1)) == 0 ? NGHTTP2_HPACK_HUFFMAN_FLAG_ACCEPTED : 0;

    /* If we have unread 4 bits or more, do FSM decode */
    if (nbits & 4) {
      t = hpack_huffman_decode_table[ctx->fstate][c & 0xFU];
      if (t.flags & NGHTTP2_HPACK_HUFFMAN_FLAG_SYM) {
        *p++ = t.sym;
      }

      ctx->fstate = t.fstate;
      ctx->flags = t.flags;
    }
  } else if (src == end) {
    return p - dest;
  }

  nwrite = hpack_huffman_decode_fsm(ctx, p, src, end, fin);
  if (nwrite < 0) {
    return nwrite;
  }

  return p - dest + nwrite;
}
