/*
 * An 8x16 BDF font to a VGA text-mode font: 256 glyphs in code page 437
 * order, sixteen bytes each, as the C source of dev/vgafont.c.
 *
 *	make vgafont
 *	obj/bdf2cp437 extern/spleen/spleen-8x16.bdf > dev/vgafont.c
 *
 * The BDF is indexed by Unicode, the VGA by byte, and the bytes the kernel
 * and its programs print above 0x7F are code page 437's: box drawing,
 * shades, accented letters.  A code point the font lacks is drawn here
 * (draw[] below) or is a fatal error, so the table never holds a blank
 * where a glyph was meant.
 *
 * The BDF's leading COMMENT lines, its copyright, are carried into the
 * output.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	GLYPH_W		8
#define	GLYPH_H		16
#define	GLYPH_YOFF	(-4)	/* descent: the bitmap's bottom row */
#define	NCODE		0x10000	/* the Basic Multilingual Plane */
#define	NCOMMENT	32

/* Code page 437, byte to Unicode.  0x00 is a blank cell, not a glyph. */
static const uint16_t	cp437[256] = {
	0x0000, 0x263A, 0x263B, 0x2665, 0x2666, 0x2663, 0x2660, 0x2022,
	0x25D8, 0x25CB, 0x25D9, 0x2642, 0x2640, 0x266A, 0x266B, 0x263C,
	0x25BA, 0x25C4, 0x2195, 0x203C, 0x00B6, 0x00A7, 0x25AC, 0x21A8,
	0x2191, 0x2193, 0x2192, 0x2190, 0x221F, 0x2194, 0x25B2, 0x25BC,
	0x0020, 0x0021, 0x0022, 0x0023, 0x0024, 0x0025, 0x0026, 0x0027,
	0x0028, 0x0029, 0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F,
	0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
	0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
	0x0040, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
	0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F,
	0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
	0x0058, 0x0059, 0x005A, 0x005B, 0x005C, 0x005D, 0x005E, 0x005F,
	0x0060, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
	0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F,
	0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
	0x0078, 0x0079, 0x007A, 0x007B, 0x007C, 0x007D, 0x007E, 0x2302,
	0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7,
	0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
	0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9,
	0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
	0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA,
	0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
	0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
	0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
	0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
	0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
	0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
	0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
	0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4,
	0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
	0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248,
	0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};

/*
 * Glyphs the font lacks, drawn here to sit beside its own: the pointers
 * as tall as its triangles (U+25B2), the right angle in the x-height.
 */
struct drawn {
	uint16_t	d_code;
	uint8_t		d_rows[GLYPH_H];
};

static const struct drawn	draw[] = {
	{ 0x25BA, { 0, 0, 0, 0, 0, 0xC0, 0xF0, 0xFC, 0xFE, 0xFC, 0xF0, 0xC0,
	    0, 0, 0, 0 } },
	{ 0x25C4, { 0, 0, 0, 0, 0, 0x06, 0x1E, 0x7E, 0xFE, 0x7E, 0x1E, 0x06,
	    0, 0, 0, 0 } },
	{ 0x221F, { 0, 0, 0, 0, 0, 0, 0x40, 0x40, 0x40, 0x40, 0x7E, 0,
	    0, 0, 0, 0 } },
};

static uint8_t	glyphs[NCODE][GLYPH_H];
static bool	have[NCODE];
static char	comments[NCOMMENT][256];
static int	ncomments;

static void
die(const char *msg, long line)
{

	if (line > 0)
		fprintf(stderr, "bdf2cp437: line %ld: %s\n", line, msg);
	else
		fprintf(stderr, "bdf2cp437: %s\n", msg);
	exit(1);
}

static void
read_bdf(FILE *f)
{
	char		 buf[256];
	char		*p;
	long		 code;
	long		 line;
	int		 h, w, x, y;
	int		 row;
	unsigned int	 bits;
	bool		 in_bitmap;
	bool		 header;

	code      = -1;
	line      = 0;
	row       = 0;
	in_bitmap = false;
	header    = true;
	while (fgets(buf, sizeof(buf), f) != NULL) {
		line++;
		if (header && strncmp(buf, "STARTFONT", 9) == 0)
			continue;
		if (header && strncmp(buf, "COMMENT", 7) == 0) {
			if (ncomments < NCOMMENT) {
				p = comments[ncomments++];
				snprintf(p, sizeof(comments[0]), "%s",
				    buf[7] == ' ' ? buf + 8 : buf + 7);
				p[strcspn(p, "\r\n")] = '\0';
			}
			continue;
		}
		header = false;
		if (strncmp(buf, "STARTCHAR", 9) == 0) {
			code = -1;
			in_bitmap = false;
		} else if (sscanf(buf, "ENCODING %ld", &code) == 1) {
			if (code >= NCODE)
				code = -1;	/* beyond the BMP: not ours */
		} else if (sscanf(buf, "BBX %d %d %d %d", &w, &h, &x, &y) ==
		    4) {
			if (code >= 0 && (w != GLYPH_W || h != GLYPH_H ||
			    x != 0 || y != GLYPH_YOFF))
				die("a glyph that is not 8x16 on the baseline",
				    line);
		} else if (strncmp(buf, "BITMAP", 6) == 0) {
			in_bitmap = true;
			row = 0;
		} else if (strncmp(buf, "ENDCHAR", 7) == 0) {
			if (code >= 0 && in_bitmap) {
				if (row != GLYPH_H)
					die("a bitmap not sixteen rows", line);
				have[code] = true;
			}
			in_bitmap = false;
		} else if (in_bitmap && code >= 0) {
			if (row >= GLYPH_H || sscanf(buf, "%x", &bits) != 1 ||
			    bits > 0xFF)
				die("a bitmap row that is not one byte", line);
			glyphs[code][row++] = (uint8_t)bits;
		}
	}
	if (ferror(f))
		die("read error", 0);
}

static void
emit(void)
{
	const uint8_t	*g;
	const char	*p;
	size_t		 d;
	int		 c, i;
	uint16_t	 u;
	bool		 drawn;

	printf("/*-\n * SPDX-License-Identifier: BSD-2-Clause\n *\n");
	printf(" * Generated by tools/bdf2cp437.c (make vgafont); edit the "
	    "BDF or the tool,\n * not this.\n *\n");
	for (i = 0; i < ncomments; i++) {
		/* The BDF's comment is a C comment already: take its text. */
		p = comments[i];
		if (strcmp(p, "/*") == 0 || strcmp(p, " */") == 0)
			continue;
		if (strncmp(p, " *", 2) == 0)
			p += 2;
		if (*p == ' ')
			p++;
		if (strncmp(p, "SPDX", 4) == 0)
			continue;	/* said once, at the top */
		printf(" *%s%s\n", *p == '\0' ? "" : " ", p);
	}
	printf(" * (The LICENSE file is extern/spleen/LICENSE.)\n");
	printf(" *\n * Drawn by the tool, the font having none:");
	for (d = 0; d < sizeof(draw) / sizeof(draw[0]); d++)
		printf(" U+%04X", (unsigned)draw[d].d_code);
	printf(".\n */\n\n#include <stdint.h>\n\n#include \"vgafont.h\"\n\n");
	printf("const uint8_t\tvgafont[VGAFONT_GLYPHS][VGAFONT_HEIGHT] = {\n");

	for (c = 0; c < 256; c++) {
		u = cp437[c];
		g = NULL;
		drawn = false;
		for (d = 0; d < sizeof(draw) / sizeof(draw[0]); d++) {
			if (draw[d].d_code == u) {
				g = draw[d].d_rows;
				drawn = true;
			}
		}
		if (g == NULL && u != 0) {
			if (!have[u]) {
				fprintf(stderr, "bdf2cp437: U+%04X (byte "
				    "0x%02X) is not in the font\n",
				    (unsigned)u, (unsigned)c);
				exit(1);
			}
			g = glyphs[u];
		}
		printf("\t/* 0x%02X U+%04X%s */\n\t{", (unsigned)c, (unsigned)u,
		    drawn ? ", drawn" : "");
		for (i = 0; i < GLYPH_H; i++) {
			printf("%s0x%02x%s", i == 8 ? "\t  " : " ",
			    g == NULL ? 0 : (unsigned)g[i],
			    i == GLYPH_H - 1 ? " },\n" : i == 7 ? ",\n" : ",");
		}
	}
	printf("};\n");
}

int
main(int argc, char **argv)
{
	FILE	*f;

	if (argc != 2) {
		fprintf(stderr, "usage: bdf2cp437 font.bdf > vgafont.c\n");
		return (2);
	}
	f = fopen(argv[1], "r");
	if (f == NULL) {
		perror(argv[1]);
		return (1);
	}
	read_bdf(f);
	fclose(f);
	emit();
	return (0);
}
