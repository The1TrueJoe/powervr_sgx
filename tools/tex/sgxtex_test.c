/*
 * sgxtex_test: prints sgxtex's texel offsets and blit words in a form
 * check_c.py compares with tex.py / present.py (which check.py and
 * present.py --check compare with the DDK's captures).
 *   cc -O1 -o sgxtex_test sgxtex_test.c sgxtex.c && ./sgxtex_test | python3 check_c.py
 */
#include <stdio.h>

#include "sgxtex.h"

static const uint32_t sizes[][3] = { { 1, 1, 1 }, { 2, 1, 2 }, { 8, 32, 4 }, { 64, 64, 4 }, { 128, 32, 2 },
				     { 256, 256, 4 }, { 5, 7, 4 }, { 100, 30, 4 }, { 16, 16, 1 } };

int main(void)
{
	for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
		uint32_t w = sizes[i][0], h = sizes[i][1], bpp = sizes[i][2];

		for (uint32_t lv = 0; (w >> lv) || (h >> lv); lv++) {
			uint32_t lw = w >> lv ? w >> lv : 1, lh = h >> lv ? h >> lv : 1;

			printf("tex %u %u %u %u", w, h, bpp, lv);
			for (uint32_t y = 0; y < lh; y++)
				for (uint32_t x = 0; x < lw; x++)
					printf(" %zu", sgxtex_texel_offset(x, y, w, h, bpp, lv));
			printf("\n");
		}
	}
	{
		/* EGL's swap context in the probe captures, and a 512x384 crop blit */
		struct sgxtex_blit_ctx c = { 0x3e107000, 0x2e003000, 0x2e005000, 0x2e003020, 0x370018e0, 0x37002000 };
		const uint32_t blits[][6] = { { 0x3e265000, 720, 480, 736, 0x3e10c000, 736 },
					      { 0x3e281d80, 512, 384, 736, 0x3e10c000, 736 } };
		uint32_t w[SGXTEX_BLIT_BG_WORDS];
		struct sgxpbe p;

		for (unsigned i = 0; i < 2; i++) {
			const uint32_t *b = blits[i];

			printf("blit %#x %u %u %u %#x %u\n", b[0], b[1], b[2], b[3], b[4], b[5]);
			sgxtex_blit_command(w, &c, b[1], b[2]);
			printf("words %#x", 0x32031000u);	/* the swap context's CCB */
			for (int k = 0; k < SGXTEX_BLIT_CMD_WORDS; k++)
				printf(" %#x", w[k]);
			printf("\n");
			sgxtex_blit_bg(w, &c, b[1], b[2]);
			printf("words %#x", c.bg);
			for (int k = 0; k < SGXTEX_BLIT_BG_WORDS; k++)
				printf(" %#x", w[k]);
			printf("\n");
			sgxtex_blit_pixel_program(w, &c, b[0], b[1], b[2], b[3]);
			printf("words %#x", c.pds_primary);
			for (int k = 0; k < SGXTEX_BLIT_PDS_WORDS; k++)
				printf(" %#x", w[k]);
			printf("\n");
			sgxpbe_words(&p, b[1], b[2], b[5], b[4], SGXPBE_FMT_BGRA8888, 0, 0);
			sgxpbe_eot_program(w, &p);
			printf("words %#x", c.eot_use);
			for (int k = 0; k < SGXPBE_EOT_WORDS; k++)
				printf(" %#x", w[k]);
			printf("\n");
		}
	}
	{
		/* the SGX544's clear of stores: check_c.py assembles clear_stores.py --usse2 to compare */
		static const uint32_t cl[][6] = { { 0x3000a000, 0xff00ff00, 64, 64, 64, 1 },
						  { 0x3000a000, 0x12345678, 16, 16, 64, 1 },
						  { 0x30010000, 0xcafef00d, 1, 1, 64, 0 } };
		uint32_t w[2048];

		for (unsigned i = 0; i < sizeof cl / sizeof *cl; i++) {
			uint32_t n = sgxtex_usse2_clear_stores(w, 2048, cl[i][0], cl[i][1], cl[i][2], cl[i][3],
							       cl[i][4], cl[i][5]);

			printf("usse2clear %#x %#x %u %u %u %u", cl[i][0], cl[i][1], cl[i][2], cl[i][3], cl[i][4],
			       cl[i][5]);
			for (uint32_t j = 0; j < n; j++)
				printf(" %#x", w[j]);
			printf("\n");
		}
	}
	{
		/*
		 * The SGX544 forms powervr_sgx_blit -b tests (values to test, not facts): the
		 * block's PDS words with the rows field at bit 28, the pixel control word, the
		 * background as an object, for a 64x64 target. Checked here, not by check_c.py.
		 */
		struct sgxtex_core k = { .pds_base = 0xf0000000, .use_base = 0xe0000000, .use_window_log2 = 19,
					 .pds_8word = 1, .tile_w_log2 = 4, .usse2 = 1, .bg_pds_full = 1,
					 .bg_rows_shift = 28, .bg_rows_set = 1, .bg_rows = { 0, 1 },
					 .bg_pctl = 0x0801e000, .bg_object = 1 };
		struct sgxtex_blit_ctx c = { .bg = 0x10001000, .pds_secondary = 0xf0000000, .pds_primary = 0xf0002000 };
		static const uint32_t want[SGXTEX_BLIT_BG_WORDS] = {
			0x0f000000, 0x0801e000, 0x1f000200, 0, 0, 0x3f800000, 0, 0, 0x3f800000, 2, 0,
			0x40004000, 0x3f800000, 0x44004000, 0x3f800000, 0x40004400, 0x3f800000,
		};
		static const struct sgxtex_core sgx545 = {
			.pds_base = 0x2e000000u, .use_base = 0x37000000u, .use_window_log2 = 19, .tile_w_log2 = 5,
		};
		uint32_t w[SGXTEX_BLIT_BG_WORDS];
		int bad = 0;

		sgxtex_set_core(&k);
		sgxtex_blit_bg(w, &c, 64, 64);
		for (int i = 0; i < SGXTEX_BLIT_BG_WORDS; i++)
			if (w[i] != want[i]) {
				fprintf(stderr, "sgx544 bg word %d: %#x, want %#x\n", i, w[i], want[i]);
				bad = 1;
			}
		sgxtex_set_core(&sgx545);
		if (bad)
			return 1;
	}
	return 0;
}
