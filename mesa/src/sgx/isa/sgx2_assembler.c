/*
 * Copyright © 2026 Joseph Telaak
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx2-asm: assemble the USSE2 text notation (sgx2.xml), one instruction
 * per line.
 *
 *    sgx2-asm [-c core] [-b | -L] [-o out] [file...]
 *
 * As sgx-asm: one output per input instruction, in order: "<lo> <hi>" in hex
 * (the default), the words low word first and little endian (-b), or a
 * listing "<offset>: <lo> <hi>  <disassembly>" (-L). Blank lines and lines
 * starting with '#' are skipped; ';' starts a comment. -c selects the core
 * (544 or sgx544, the default). Errors go to stderr as
 * "<file>:<line>: <text>: <message>"; the exit status is 1 if there was one.
 */

#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sgx2_isa.h"

enum out_mode {
   OUT_HEX,
   OUT_BIN,
   OUT_LIST,
};

struct asm_state {
   unsigned core;
   enum out_mode mode;
   FILE *out;
   unsigned offset;
   unsigned errors;
};

static void
put_le32(FILE *out, uint32_t v)
{
   uint8_t b[4] = {v, v >> 8, v >> 16, v >> 24};

   fwrite(b, 1, sizeof(b), out);
}

static void
assemble_line(struct asm_state *st, const char *name, unsigned lineno,
              char *line)
{
   struct sgx2_isa_instr I;
   char err[256];

   line[strcspn(line, "\r\n")] = '\0';
   char *text = line + strspn(line, " \t");
   if (!*text || *text == '#' || *text == ';')
      return;

   if (!sgx2_isa_asm_line(text, &I, err, sizeof(err))) {
      fprintf(stderr, "%s:%u: %s: %s\n", name, lineno, text, err);
      st->errors++;
      return;
   }

   uint64_t w = sgx2_isa_encode(&I, st->core);
   uint32_t lo = w, hi = w >> 32;

   switch (st->mode) {
   case OUT_HEX:
      fprintf(st->out, "%08x %08x\n", lo, hi);
      break;
   case OUT_BIN:
      put_le32(st->out, lo);
      put_le32(st->out, hi);
      break;
   case OUT_LIST: {
      char dis[512];

      sgx2_disasm_one(w, st->core, dis, sizeof(dis));
      fprintf(st->out, "%06x: %08x %08x  %s\n", st->offset, lo, hi, dis);
      break;
   }
   }
   st->offset += 8;
}

static void
assemble_file(struct asm_state *st, const char *name, FILE *in)
{
   char line[1024];
   unsigned lineno = 0;

   while (fgets(line, sizeof(line), in)) {
      lineno++;
      assemble_line(st, name, lineno, line);
   }
}

/* "544" or "sgx544"; 0 if sgx2.xml doesn't describe it */
static unsigned
parse_core(const char *arg)
{
   char *end;

   if (!strncmp(arg, "sgx", 3))
      arg += 3;
   unsigned long core = strtoul(arg, &end, 10);
   return *arg && !*end && core && sgx2_isa_core_supported(core) ? core : 0;
}

static void
usage(void)
{
   fprintf(stderr, "usage: sgx2-asm [-c core] [-b | -L] [-o out] [file...]\n");
   exit(2);
}

int
main(int argc, char **argv)
{
   struct asm_state st = {
      .core = SGX2_ISA_CORE_SGX544,
      .mode = OUT_HEX,
   };
   const char *out_name = NULL;
   int opt;

   while ((opt = getopt(argc, argv, "c:bLo:h")) != -1) {
      switch (opt) {
      case 'c':
         st.core = parse_core(optarg);
         if (!st.core) {
            fprintf(stderr, "sgx2-asm: core %s is not in sgx2.xml\n", optarg);
            return 2;
         }
         break;
      case 'b':
         st.mode = OUT_BIN;
         break;
      case 'L':
         st.mode = OUT_LIST;
         break;
      case 'o':
         out_name = optarg;
         break;
      default:
         usage();
      }
   }

   st.out =
      out_name ? fopen(out_name, st.mode == OUT_BIN ? "wb" : "w") : stdout;
   if (!st.out) {
      fprintf(stderr, "sgx2-asm: %s: %s\n", out_name, strerror(errno));
      return 2;
   }

   if (optind == argc)
      assemble_file(&st, "<stdin>", stdin);
   for (int i = optind; i < argc; i++) {
      FILE *in = fopen(argv[i], "r");

      if (!in) {
         fprintf(stderr, "sgx2-asm: %s: %s\n", argv[i], strerror(errno));
         st.errors++;
         continue;
      }
      assemble_file(&st, argv[i], in);
      fclose(in);
   }

   if (fclose(st.out)) {
      fprintf(stderr, "sgx2-asm: write error: %s\n", strerror(errno));
      return 2;
   }
   return st.errors ? 1 : 0;
}
