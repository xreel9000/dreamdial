/* SPDX-License-Identifier: MPL-2.0 */
/* V.42bis data compression (ITU-T V.42 bis, 01/90): one encoder (user bytes -> octets for LAPM I frames)
 * and one decoder (I-frame octets -> user bytes), each with its own dictionary.
 *
 * Dictionary (6): N2 codewords; 0..2 control (ETM / FLUSH / STEPUP in compressed mode), 3..258 the
 * 256 single-character roots, N5 = 259 .. N2-1 strings added as the data goes by (6.4) and recycled
 * leaf-first by the C1 sweep (6.5). The string being matched never takes the entry created by the
 * previous termination (6.3 b), so the decoder never meets a codeword it does not know yet.
 *
 * Encoder modes (7): transparent (octets as they are, escape character + command for ECM / EID / RESET,
 * the escape cycling by 51 whenever it occurs in the data, 9.2) and compressed (codewords of C2 bits,
 * packed LSB first, STEPUP before a codeword that needs a wider C2). The dictionary is maintained in
 * both modes, so the decoder runs the same string matching on transparent data. Mode changes and
 * flushes terminate the current string; the next character then completes the dictionary update
 * (7.8.1 a, 7.8.2 b, 7.9 b), on both sides through the same 'pending' rule.
 *
 * Compressibility test (7.8, left to the implementer): per window of 256 input characters, transparent
 * mode estimates the compressed size from the strings the matcher terminated (C2 bits each) and goes
 * compressed below 7/8 of 8 bits per character; compressed mode goes transparent when it spent more
 * than 8 bits per character. */
#ifndef SV_V42BIS_H
#define SV_V42BIS_H
#include <stdint.h>

#define V42BIS_MAX_N2 4096
#define V42BIS_NONE   0xFFFF

typedef struct {
    uint16_t parent[V42BIS_MAX_N2], first[V42BIS_MAX_N2], next[V42BIS_MAX_N2];
    uint8_t  ch[V42BIS_MAX_N2], depth[V42BIS_MAX_N2], used[V42BIS_MAX_N2];
    int      n2, n7, c1;
    int      latest;             /* entry created by the last termination (6.3 b), NONE if none */
    int      cur, pend;          /* string being matched; terminated string waiting for its next character */
} v42bis_dict;

typedef struct {
    v42bis_dict d;
    int      n1, c2, c3, compressed, esc, want_switch, force;   /* force: 0 test, 1 never, 2 always compressed */
    uint32_t bits; int nbits;
    long     win_in, win_bits, win_est;   /* window: characters, bits spent, bits if compressed */
    uint8_t *out; int nout, max;
    long     user_bytes, coded_bytes, ecm, etm, flushes;
} v42bis_enc;

typedef struct {
    v42bis_dict d;
    int      n1, c2, compressed, esc, esc_seen, prev, error;
    uint32_t bits; int nbits;
    long     coded_bytes, user_bytes;
} v42bis_dec;

void v42bis_enc_init(v42bis_enc *e, int n2, int n7);
/* encode n user bytes; out needs room for 2 n + 16 octets. Returns octets written. */
int  v42bis_encode(v42bis_enc *e, const uint8_t *in, int n, uint8_t *out, int max);
/* C-FLUSH: everything pending leaves, octet aligned (needs 8 octets of room) */
int  v42bis_flush(v42bis_enc *e, uint8_t *out, int max);
int  v42bis_enc_pending(const v42bis_enc *e);        /* 1 if a flush would produce output */

void v42bis_dec_init(v42bis_dec *d, int n2, int n7);
/* decode n octets; out needs room for n * N7 + N7 bytes. Returns bytes written, -1 = C-ERROR (5.8). */
int  v42bis_decode(v42bis_dec *d, const uint8_t *in, int n, uint8_t *out, int max);

#endif
