/*
 * Copyright © 2026 Joseph Telaak
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The USSE2 disassembler: isaspec's generated decoder plus what sgx2.xml
 * leaves to C: "custom" fields, printed only when they differ from their
 * default, and tidying the trailing "[...]" (empty brackets, runs of
 * spaces).
 */

#include <ctype.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "sgx2-isa.h"
#include "sgx2_isa.h"

/* An unnamed field: "<bits>=n", only when n isn't the usual value. */
static bool
print_unnamed(struct isa_print_state *print, const char *name, uint64_t v)
{
   for (unsigned u = 0; u < SGX2_ISA_UNNAMED_COUNT; u++) {
      const struct sgx2_isa_unnamed_field *f = &sgx2_isa_unnamed_fields[u];

      if (strcmp(name, f->field))
         continue;
      if (v != f->usual)
         isa_print(print, " %s=%" PRIu64, f->text, v);
      return true;
   }
   return false;
}

static void
print_custom(struct isa_print_state *print, const char *name, uint64_t v)
{
   if (print_unnamed(print, name, v))
      return;
   if (!strcmp(name, "NODST")) {
      if (v != SGX2_ISA_TEST_NODST_VAL_DEFAULT)
         isa_print(print, " nodst=%" PRIu64, v);
   } else if (!strcmp(name, "IMM16") || !strcmp(name, "LIMM")) {
      isa_print(print, "#%" PRIu64, v);
   } else if (!strcmp(name, "SELREG")) {
      /* sel's mask register: the condition and the destination, plain
       * r (r0 is a value the words carry) */
      isa_print(print, " r%" PRIu64, v);
   } else if (!strcmp(name, "RAWLO") || !strcmp(name, "RAWHI")) {
      isa_print(print, "0x%08" PRIx64, v);
   } else if (!strcmp(name, "SL0") || !strcmp(name, "SL1") ||
              !strcmp(name, "SL2") || !strcmp(name, "SL3")) {
      /* smlsi operand: bit 8 = swizzle, else a signed 8-bit increment */
      if (v & SGX2_ISA_SMLSI_SWIZZLE_FLAG) {
         isa_print(print, "#0.");
         for (unsigned i = 0; i < SGX2_ISA_SMLSI_LANES; i++)
            isa_print(print, "%c", "xyzw"[(v >> (SGX2_ISA_SMLSI_LANE_BITS * i)) &
                                          SGX2_ISA_SMLSI_LANE_MASK]);
      } else {
         isa_print(print, "#%d", (int)(int8_t)(v & SGX2_ISA_SMLSI_STEP_MASK));
      }
   } else if (v) {
      /* ROT, LIM0-2, F2_15, H12_15, EN, EIMM: " name=value" */
      static const struct {
         const char *field, *text;
      } names[] = {
         {"EN", "n"}, {"EIMM", "imm"},
      };
      for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
         if (!strcmp(name, names[i].field)) {
            isa_print(print, " %s=%" PRIu64, names[i].text, v);
            return;
         }
      }
      isa_print(print, " ");
      for (const char *c = name; *c; c++)
         isa_print(print, "%c", tolower((unsigned char)*c));
      isa_print(print, "=%" PRIu64, v);
   }
}

/*
 * The XML separates bracket items with spaces whether or not they print:
 * collapse the runs, trim inside the brackets, drop an empty " []".
 */
static void
tidy(char *s)
{
   char *d, *e;

   for (char *p = s; *p; p++) {
      if (*p == '\n' || *p == '\t')
         *p = ' ';
   }
   e = s + strlen(s);
   while (e > s && e[-1] == ' ')
      *--e = '\0';

   char *lb = strrchr(s, '[');
   if (!lb || e == s || e[-1] != ']' || (lb > s && lb[-1] != ' '))
      return;

   d = lb + 1;
   bool space = false;
   for (char *p = lb + 1; *p; p++) {
      if (*p == ' ') {
         space = true;
         continue;
      }
      if (space && d > lb + 1 && *p != ']')
         *d++ = ' ';
      space = false;
      *d++ = *p;
   }
   *d = '\0';
   if (!strcmp(lb, "[]"))
      lb[-1] = '\0';
}

bool
sgx2_disasm_one(uint64_t word, unsigned core, char *buf, size_t size)
{
   uint32_t words[2] = {(uint32_t)word, (uint32_t)(word >> 32)};
   char *text = NULL;
   size_t len = 0;
   FILE *out = open_memstream(&text, &len);

   if (!out)
      return false;

   sgx2_isa_disasm(words, sizeof(words), out,
                   &(struct isa_decode_options){
                      .gpu_id = sgx2_isa_gpu_id(core),
                      .show_errors = true,
                      .field_print_cb = print_custom,
                   });
   fclose(out);

   tidy(text);
   bool ok = !strstr(text, "no match") && !strstr(text, "unexpected bits") &&
             !strstr(text, "dontcare");
   snprintf(buf, size, "%s", text);
   free(text);
   return ok;
}

void
sgx2_disasm(const uint32_t *words, unsigned n, FILE *out, unsigned core)
{
   char line[512];

   for (unsigned i = 0; i < n; i++) {
      uint64_t w = words[2 * i] | (uint64_t)words[2 * i + 1] << 32;

      sgx2_disasm_one(w, core, line, sizeof(line));
      fprintf(out, "%08x %08x  %s\n", words[2 * i], words[2 * i + 1], line);
   }
}
