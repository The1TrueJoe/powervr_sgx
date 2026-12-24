/*
 * Copyright © 2026 Joseph Telaak
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Round trip for the USSE2 (sgx2.xml) encoder, disassembler and assembler,
 * as sgx_isa_test.c does for sgx.xml: each line of the input is an
 * instruction in the text notation, optionally followed by "; <lo> <hi>",
 * the expected words (anything after them is ignored). The line is
 * assembled, encoded, compared with the expected words, disassembled, and
 * the text compared with the line; the expected words are also
 * disassembled on their own and must give the line, and must not decode
 * as "unknown" when their class has forms. "<a> == <b>" checks
 * another spelling: a and b must assemble to the same words. "reject
 * <text>" must not assemble. The core checks run first.
 *
 *    sgx2_isa_test [-t] [-f N] file...
 *
 * -t prints the encoding table ("<text> ; <lo> <hi>") on stdout.
 * -f N decodes N random words; every word that decodes cleanly must
 *      assemble back to itself.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sgx2_isa.h"

static char *
trim(char *s)
{
   while (*s == ' ' || *s == '\t')
      s++;
   char *e = s + strlen(s);
   while (e > s &&
          (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r'))
      *--e = '\0';
   return s;
}

/* a == b up to runs of whitespace */
static bool
same_text(const char *a, const char *b)
{
   for (;;) {
      bool sa = *a == ' ' || *a == '\t', sb = *b == ' ' || *b == '\t';
      if (sa != sb)
         return false;
      while (*a == ' ' || *a == '\t')
         a++;
      while (*b == ' ' || *b == '\t')
         b++;
      if (*a != *b)
         return false;
      if (!*a)
         return true;
      a++;
      b++;
   }
}

static unsigned
run_file(const char *path, bool table, unsigned *count)
{
   FILE *f = fopen(path, "r");
   char line[512];
   unsigned fails = 0, lineno = 0;

   if (!f) {
      perror(path);
      return 1;
   }

   while (fgets(line, sizeof(line), f)) {
      lineno++;
      char *text = trim(line);
      if (!*text || *text == '#') {
         if (table)
            printf("%s\n", text);
         continue;
      }

      char *semi = strchr(text, ';');
      uint32_t want[2];
      bool have_want = false;
      if (semi) {
         *semi = '\0';
         have_want = sscanf(semi + 1, "%x %x", &want[0], &want[1]) == 2;
         text = trim(text);
      }

      struct sgx2_isa_instr I;
      char err[256], dis[512];
      if (!strncmp(text, "reject ", 7)) {
         char *t = trim(text + 7);
         (*count)++;
         if (sgx2_isa_asm_line(t, &I, err, sizeof(err))) {
            fprintf(stderr, "%s:%u: %s: assembles, expected an error\n", path,
                    lineno, t);
            fails++;
         }
         continue;
      }
      char *eq = strstr(text, " == ");
      if (eq) {
         struct sgx2_isa_instr J;
         *eq = '\0';
         char *alt = trim(text), *canon = trim(eq + 4);
         if (!sgx2_isa_asm_line(alt, &I, err, sizeof(err)) ||
             !sgx2_isa_asm_line(canon, &J, err, sizeof(err))) {
            fprintf(stderr, "%s:%u: %s == %s: %s\n", path, lineno, alt, canon,
                    err);
            fails++;
            continue;
         }
         (*count)++;
         if (sgx2_isa_encode(&I, 0) != sgx2_isa_encode(&J, 0)) {
            fprintf(stderr, "%s:%u: %s and %s encode differently\n", path,
                    lineno, alt, canon);
            fails++;
         }
         continue;
      }
      if (!sgx2_isa_asm_line(text, &I, err, sizeof(err))) {
         fprintf(stderr, "%s:%u: %s: %s\n", path, lineno, text, err);
         fails++;
         continue;
      }
      (*count)++;

      uint64_t w = sgx2_isa_encode(&I, 0);
      uint32_t lo = w, hi = w >> 32;
      bool ok = true;

      if (have_want && (lo != want[0] || hi != want[1])) {
         fprintf(stderr, "%s:%u: %s: encoded %08x %08x, expected %08x %08x\n",
                 path, lineno, text, lo, hi, want[0], want[1]);
         ok = false;
      }
      if (!sgx2_disasm_one(w, 0, dis, sizeof(dis)) || !same_text(dis, text)) {
         fprintf(stderr, "%s:%u: %s: %08x %08x disassembles as: %s\n", path,
                 lineno, text, lo, hi, dis);
         ok = false;
      }
      if (have_want) {
         uint64_t ww = want[0] | (uint64_t)want[1] << 32;
         if (!sgx2_disasm_one(ww, 0, dis, sizeof(dis)) ||
             !same_text(dis, text)) {
            fprintf(stderr, "%s:%u: %08x %08x disassembles as: %s\n", path,
                    lineno, want[0], want[1], dis);
            ok = false;
         }
         /* a word of a class sgx2.xml describes is never unknown */
         if (!sgx2_isa_unknown_opc(FIELD_GET(SGX2_ISA_CLASS_MASK, ww)) &&
             !strncmp(dis, "unknown", strlen("unknown"))) {
            fprintf(stderr, "%s:%u: %08x %08x: its class has forms, but it "
                    "decodes as unknown\n", path, lineno, want[0], want[1]);
            ok = false;
         }
      }
      if (!ok)
         fails++;
      if (table)
         printf("%-60s ; %08x %08x\n", text, lo, hi);
   }
   fclose(f);
   return fails;
}

/*
 * The core: 0 and SGX544 encode and decode alike; a core sgx2.xml doesn't
 * describe is refused, and its words don't decode.
 */
static unsigned
core_checks(unsigned *count)
{
   const char *text = "or r0, sa12, #0 [skipinv]";
   struct sgx2_isa_instr I;
   char err[256], dis[512];
   unsigned fails = 0;

   if (!sgx2_isa_asm_line(text, &I, err, sizeof(err))) {
      fprintf(stderr, "core: %s: %s\n", text, err);
      return 1;
   }
   (*count)++;
   uint64_t w = sgx2_isa_encode(&I, 0);
   if (sgx2_isa_encode(&I, SGX2_ISA_CORE_SGX544) != w) {
      fprintf(stderr, "core: core 544 encodes differently from 0\n");
      fails++;
   }
   if (!sgx2_disasm_one(w, SGX2_ISA_CORE_SGX544, dis, sizeof(dis))) {
      fprintf(stderr, "core: core 544 doesn't decode %s\n", text);
      fails++;
   }
   if (sgx2_isa_gpu_id(0) != 54400 || sgx2_isa_gpu_id(544) != 54400) {
      fprintf(stderr, "core: gpu_id %u, expected 54400\n", sgx2_isa_gpu_id(0));
      fails++;
   }
   if (!sgx2_isa_core_supported(0) || !sgx2_isa_core_supported(544) ||
       sgx2_isa_core_supported(545)) {
      fprintf(stderr, "core: sgx2_isa_core_supported() is wrong\n");
      fails++;
   }
   if (sgx2_disasm_one(w, 545, dis, sizeof(dis))) {
      fprintf(stderr, "core: core 545 decodes %s\n", dis);
      fails++;
   }
   return fails;
}

static uint64_t
rnd64(uint64_t *x)
{
   /* xorshift64* */
   *x ^= *x >> 12;
   *x ^= *x << 25;
   *x ^= *x >> 27;
   return *x * 0x2545f4914f6cdd1dull;
}

static unsigned
fuzz(unsigned n, unsigned *count)
{
   uint64_t seed = 0x5a5a1234deadbeefull;
   unsigned fails = 0, decoded = 0;

   for (unsigned i = 0; i < n; i++) {
      uint64_t w = rnd64(&seed);
      /* bias towards valid words: clear a random set of bits; every other
       * word gets a random class */
      w &= rnd64(&seed) | rnd64(&seed);
      if (i & 4)
         w = (w & ~(0x1full << 59)) | (rnd64(&seed) & 0x1full) << 59;
      char dis[512], err[256], dis2[512];
      struct sgx2_isa_instr I;

      if (!sgx2_disasm_one(w, 0, dis, sizeof(dis)))
         continue;
      decoded++;
      if (!sgx2_isa_asm_line(dis, &I, err, sizeof(err))) {
         if (fails++ < 40)
            fprintf(stderr, "fuzz: %08x %08x: %s: %s\n", (uint32_t)w,
                    (uint32_t)(w >> 32), dis, err);
         continue;
      }
      uint64_t w2 = sgx2_isa_encode(&I, 0);
      if (w2 != w) {
         sgx2_disasm_one(w2, 0, dis2, sizeof(dis2));
         /* The smp coordinate's internal-register alias (fields 124-127,
          * r124-r127) and pair fields 62-63 print the same r124/r126 text;
          * a re-encode that decodes to the same text is that alias. */
         if (!same_text(dis, dis2) && fails++ < 40)
            fprintf(stderr, "fuzz: %08x %08x: %s -> %08x %08x %s\n",
                    (uint32_t)w, (uint32_t)(w >> 32), dis, (uint32_t)w2,
                    (uint32_t)(w2 >> 32), dis2);
      }
   }
   *count += decoded;
   fprintf(stderr, "fuzz: %u of %u random words decoded\n", decoded, n);
   return fails;
}

int
main(int argc, char **argv)
{
   bool table = false;
   unsigned fails = 0, count = 0;

   fails += core_checks(&count);
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "-t")) {
         table = true;
         continue;
      }
      if (!strcmp(argv[i], "-f") && i + 1 < argc) {
         fails += fuzz(atoi(argv[++i]), &count);
         continue;
      }
      fails += run_file(argv[i], table, &count);
   }
   fprintf(stderr, "%u instructions, %u failures\n", count, fails);
   return fails ? 1 : 0;
}
