// SPDX-License-Identifier: MIT
// File names have to be ASCII: kaiHEN leaves files with other names out of folder listings. So accents are dropped, kana is written in
// romaji, and a game whose title still can't be written uses its title in another language.
#include "name.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

// DEFLATE, for the titles of newer games -------------------------------------------------------------------------------

typedef struct {
    const uint8_t *in;
    size_t size, at;
    uint32_t bits, count;
    uint8_t *out;
    size_t room, end;
    bool bad;
} Inflate;

typedef struct {
    uint16_t count[16], symbol[288];
} Codes;

static uint32_t take(Inflate *s, unsigned n) {
    while (s->count < n) {
        if (s->at == s->size) {
            s->bad = true;
            return 0;
        }
        s->bits |= (uint32_t)s->in[s->at++] << s->count;
        s->count += 8;
    }
    const uint32_t v = s->bits & ((1u << n) - 1);
    s->bits >>= n;
    s->count -= n;
    return v;
}

static void makeCodes(Codes *c, const uint8_t *lengths, unsigned n) {
    uint16_t next[16] = {0};
    memset(c, 0, sizeof *c);
    for (unsigned i = 0; i < n; i++) c->count[lengths[i]]++;
    c->count[0] = 0;
    for (unsigned i = 1; i < 16; i++) next[i] = next[i - 1] + c->count[i - 1];
    for (unsigned i = 0; i < n; i++)
        if (lengths[i]) c->symbol[next[lengths[i]]++] = (uint16_t)i;
}

static unsigned decode(Inflate *s, const Codes *c) {
    int code = 0, first = 0, index = 0;
    for (unsigned length = 1; length < 16 && !s->bad; length++) {
        code |= (int)take(s, 1);
        const int count = c->count[length];
        if (code - count < first) return c->symbol[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    s->bad = true;
    return 256;
}

static void inflateCodes(Inflate *s, const Codes *lengths, const Codes *distances) {
    static const uint16_t base[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t extra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t far[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    while (!s->bad) {
        unsigned symbol = decode(s, lengths);
        if (symbol == 256) return;
        if (symbol < 256) {
            if (s->end == s->room) s->bad = true;
            else s->out[s->end++] = (uint8_t)symbol;
            continue;
        }
        symbol -= 257;
        if (symbol >= 29) break;
        const size_t length = base[symbol] + take(s, extra[symbol]);
        const unsigned d = decode(s, distances);
        if (d >= 30) break;
        const size_t distance = far[d] + take(s, d < 4 ? 0 : d / 2 - 1);
        if (s->bad || distance > s->end || length > s->room - s->end) break;
        for (size_t i = 0; i < length; i++, s->end++) s->out[s->end] = s->out[s->end - distance];
    }
    s->bad = true;
}

static bool inflateRaw(const uint8_t *in, size_t size, uint8_t *out, size_t room) {
    Inflate s = {.in = in, .size = size, .out = out, .room = room};
    for (bool last = false; !last && !s.bad;) {
        last = take(&s, 1);
        const uint32_t type = take(&s, 2);
        uint8_t lengths[320] = {0};
        Codes a, b;
        if (type == 0) {
            s.bits = s.count = 0;
            if (s.size - s.at < 4) return false;
            const size_t n = s.in[s.at] | (size_t)s.in[s.at + 1] << 8;
            s.at += 4;
            if (n > s.size - s.at || n > s.room - s.end) return false;
            memcpy(s.out + s.end, s.in + s.at, n);
            s.at += n;
            s.end += n;
        } else if (type == 1) {
            for (unsigned i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            makeCodes(&a, lengths, 288);
            memset(lengths, 5, 30);
            makeCodes(&b, lengths, 30);
            inflateCodes(&s, &a, &b);
        } else if (type == 2) {
            static const uint8_t order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            const unsigned literals = take(&s, 5) + 257, distances = take(&s, 5) + 1, n = take(&s, 4) + 4;
            if (literals > 286 || distances > 30) return false;
            for (unsigned i = 0; i < n; i++) lengths[order[i]] = (uint8_t)take(&s, 3);
            makeCodes(&a, lengths, 19);
            memset(lengths, 0, sizeof lengths);
            for (unsigned i = 0; i < literals + distances && !s.bad;) {
                const unsigned symbol = decode(&s, &a);
                if (symbol < 16) {
                    lengths[i++] = (uint8_t)symbol;
                    continue;
                }
                if (symbol > 18 || (symbol == 16 && !i)) return false;
                const uint8_t value = symbol == 16 ? lengths[i - 1] : 0;
                const unsigned repeat = symbol == 16 ? 3 + take(&s, 2) : symbol == 17 ? 3 + take(&s, 3) : 11 + take(&s, 7);
                if (repeat > literals + distances - i) return false;
                memset(lengths + i, value, repeat);
                i += repeat;
            }
            makeCodes(&a, lengths, literals);
            makeCodes(&b, lengths + literals, distances);
            inflateCodes(&s, &a, &b);
        } else {
            return false;
        }
    }
    return !s.bad;
}

// Writing a title in ASCII -------------------------------------------------------------------------------------------

// U+00C0 to U+017F. An empty one has no letter to give.
static const char *const g_latin[] = {
    "A", "A", "A", "A", "A", "A", "AE", "C", "E", "E", "E", "E", "I", "I", "I", "I", "D", "N", "O", "O", "O", "O", "O", "x",
    "O", "U", "U", "U", "U", "Y", "Th", "ss", "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",
    "d", "n", "o", "o", "o", "o", "o", "-", "o", "u", "u", "u", "u", "y", "th", "y",
    "A", "a", "A", "a", "A", "a", "C", "c", "C", "c", "C", "c", "C", "c", "D", "d", "D", "d", "E", "e", "E", "e", "E", "e",
    "E", "e", "E", "e", "G", "g", "G", "g", "G", "g", "G", "g", "H", "h", "H", "h", "I", "i", "I", "i", "I", "i", "I", "i",
    "I", "i", "IJ", "ij", "J", "j", "K", "k", "k", "L", "l", "L", "l", "L", "l", "L", "l", "L", "l", "N", "n", "N", "n", "N",
    "n", "n", "N", "n", "O", "o", "O", "o", "O", "o", "OE", "oe", "R", "r", "R", "r", "R", "r", "S", "s", "S", "s", "S", "s",
    "S", "s", "T", "t", "T", "t", "T", "t", "U", "u", "U", "u", "U", "u", "U", "u", "U", "u", "U", "u", "W", "w", "Y", "y",
    "Y", "Z", "z", "Z", "z", "Z", "z", "s",
};
_Static_assert(sizeof g_latin / sizeof *g_latin == 0x180 - 0xC0, "a letter is missing");

// U+30A1 to U+30F6. Hiragana has the same order, 0x60 before. "*" is the small tsu, and a "+" marks the small letters that change the
// syllable before them.
static const char *const g_kana[] = {
    "+a", "a", "+i", "i", "+u", "u", "+e", "e", "+o", "o", "ka", "ga", "ki", "gi", "ku", "gu", "ke", "ge", "ko", "go", "sa", "za",
    "shi", "ji", "su", "zu", "se", "ze", "so", "zo", "ta", "da", "chi", "ji", "*", "tsu", "zu", "te", "de", "to", "do", "na", "ni",
    "nu", "ne", "no", "ha", "ba", "pa", "hi", "bi", "pi", "fu", "bu", "pu", "he", "be", "pe", "ho", "bo", "po", "ma", "mi", "mu",
    "me", "mo", "+ya", "ya", "+yu", "yu", "+yo", "yo", "ra", "ri", "ru", "re", "ro", "+wa", "wa", "i", "e", "o", "n", "vu", "ka", "ke",
};
_Static_assert(sizeof g_kana / sizeof *g_kana == 0x30F7 - 0x30A1, "a kana is missing");

typedef struct {
    char text[1024];
    size_t end;
    size_t syllable;  // where the last kana starts, or the end
    bool doubled;     // a small tsu came before
    bool kana;
    unsigned lost;    // characters that couldn't be written
} Ascii;

static void put(Ascii *a, const char *s) {
    const size_t n = strlen(s);
    if (a->end + n >= sizeof a->text) return;
    memcpy(a->text + a->end, s, n + 1);
    a->end += n;
}

static void putKana(Ascii *a, const char *s) {
    a->kana = true;
    if (*s == '*') {
        a->doubled = true;
        return;
    }
    const bool follows = a->syllable < a->end;
    if (*s == '+' && follows) {
        // ki + ya is kya, shi + ya is sha, te + i is ti, u + i is wi.
        const char *vowel = s[1] == 'y' ? s + 2 : s + 1, *syllable = a->text + a->syllable;
        const bool soft = !strncasecmp(syllable, "sh", 2) || !strncasecmp(syllable, "ch", 2) || strchr("Jj", *syllable);
        const bool alone = a->end - a->syllable == 1, capital = *syllable < 'a';
        a->text[--a->end] = 0;
        if (alone) put(a, capital ? "W" : "w");
        else if (s[1] == 'y' && !soft) put(a, "y");
        put(a, s[1] == 'w' ? "wa" : vowel);
        a->syllable = a->end;
        return;
    }
    s += *s == '+';
    const bool first = !a->end || strchr(" -(['", a->text[a->end - 1]);
    if (a->doubled && !strchr("aiueon", *s)) put(a, *s == 'c' ? "t" : (char[]){*s, 0});
    a->doubled = false;
    a->syllable = a->end;
    put(a, s);
    if (first && a->text[a->syllable] >= 'a') a->text[a->syllable] -= 'a' - 'A';
}

static uint32_t nextCharacter(const uint8_t **p) {
    const uint8_t *s = *p;
    const unsigned n = *s < 0x80 ? 0 : *s >> 5 == 6 ? 1 : *s >> 4 == 14 ? 2 : *s >> 3 == 30 ? 3 : 4;
    uint32_t c = n ? *s & (0x3F >> n) : *s;
    s++;
    for (unsigned i = 0; n < 4 && i < n; i++, s++) {
        if (*s >> 6 != 2) {
            *p = s;
            return 0xFFFD;
        }
        c = c << 6 | (*s & 0x3F);
    }
    *p = s;
    return n == 4 ? 0xFFFD : c;
}

static void putCharacter(Ascii *a, uint32_t c) {
    if (c >= 0xFF01 && c <= 0xFF5E) c -= 0xFEE0;  // full-width ASCII
    if (c >= 0x3041 && c <= 0x3096) c += 0x60;
    if (c >= 0x30A1 && c <= 0x30F6) {
        putKana(a, g_kana[c - 0x30A1]);
        return;
    }
    if (c == 0x30FC) return;  // a long vowel
    a->doubled = false;
    a->syllable = sizeof a->text;
    static const char *const roman[] = {"I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX", "X", "XI", "XII"};
    if (c >= 0x20 && c < 0x7F) put(a, (char[]){(char)c, 0});
    else if (c < 0x20 || c == 0xA0 || c == 0xB7 || c == 0x3000 || c == 0x30FB || (c >= 0x2000 && c <= 0x200A)) put(a, " ");
    else if (c >= 0xC0 && c < 0x180) put(a, g_latin[c - 0xC0]);
    else if (c >= 0x2160 && c <= 0x217B) put(a, roman[(c - 0x2160) % 16 % 12]);
    else if (c >= 0x2010 && c <= 0x2015) put(a, "-");
    else if (c == 0x2212 || c == 0x301C) put(a, "-");
    else if (c == 0x2018 || c == 0x2019 || c == 0x201C || c == 0x201D || c == 0xB4) put(a, "'");
    else if (c == 0x2026) put(a, "...");
    else if (c == 0xB2 || c == 0xB3) put(a, c == 0xB2 ? "2" : "3");
    else if (c == 0xB9) put(a, "1");
    else if (c == 0x3001) put(a, ", ");
    else if (c == 0x3002) put(a, ". ");
    else if (c == 0x0218 || c == 0x0219) put(a, c == 0x0218 ? "S" : "s");
    else if (c == 0x021A || c == 0x021B) put(a, c == 0x021A ? "T" : "t");
    else if ((c >= 0x7F && c < 0xC0) || (c >= 0x0300 && c <= 0x036F) || (c >= 0x2000 && c <= 0x2BFF) || (c >= 0x3003 && c <= 0x303F) ||
             (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF || (c >= 0x1F000 && c <= 0x1FAFF) || (c >= 0xE0000 && c <= 0xE007F))
        put(a, "");  // marks, symbols and emoji aren't part of the name
    else
        a->lost++;
}

// Makes text fit for a file name on any system.
static void clean(const char *text, char *out, size_t room) {
    size_t n = 0;
    for (const char *p = text; *p; p++) {
        const char *with = NULL;
        char one[2] = {*p, 0};
        if (*p == ':') with = p[1] == ' ' || !p[1] ? " - " : "-";
        else if (strchr("/\\|", *p)) with = "-";
        else if (*p == '"') with = "'";
        else if (strchr("?*<>", *p)) with = "";
        else with = one;
        for (; *with && n + 1 < room; with++)
            if (*with != ' ' || (n && out[n - 1] != ' ')) out[n++] = *with;
    }
    while (n && strchr(" .-", out[n - 1])) n--;
    out[n] = 0;
}

// The console's names -------------------------------------------------------------------------------------------------

#define TITLE 0x300  // a name of 0x200 bytes and a publisher of 0x100
#define VERSION_AT 0x3060
#define FORMAT_AT 0x3215
#define ALTERNATIVES_AT 0x3448
#define ALTERNATIVES 8
#define PROGRAMS_AT 0x34D4

void nameFromNacp(const uint8_t nacp[NACP_SIZE], char name[128], char version[32]) {
    name[0] = 0;
    char raw[17] = {0};
    memcpy(raw, nacp + VERSION_AT, 16);
    Ascii v = {.syllable = sizeof v.text};
    for (const uint8_t *p = (const uint8_t *)raw; *p;) putCharacter(&v, nextCharacter(&p));
    const char *number = v.text;  // without a "v" or "Ver." of its own
    if (!strncasecmp(number, "ver", 3)) number += 3;
    else if (*number == 'v' || *number == 'V') number++;
    while (*number == '.' || *number == ' ') number++;
    clean(*number ? number : v.text, version, 32);

    unsigned count = 16;
    uint8_t *titles = calloc(33, TITLE);
    if (!titles) return;
    if (nacp[FORMAT_AT] == 1) {
        const size_t size = nacp[0] | (size_t)nacp[1] << 8;
        count = size <= 0x2FFE && inflateRaw(nacp + 2, size, titles, 32 * TITLE) ? 32 : 0;
    } else {
        memcpy(titles, nacp, 16 * TITLE);
    }
    // English comes first in the list. A title in kana is only used if none is in letters.
    for (int kana = 0; kana < 2 && !name[0]; kana++) {
        for (unsigned i = 0; i < count && !name[0]; i++) {
            uint8_t *title = titles + (size_t)i * TITLE;
            title[0x1FF] = 0;
            Ascii a = {.syllable = sizeof a.text};
            for (const uint8_t *p = title; *p;) putCharacter(&a, nextCharacter(&p));
            if (!a.lost && a.kana == kana) clean(a.text, name, 128);
        }
    }
    free(titles);
}

uint32_t nacpAlternative(const uint8_t nacp[NACP_SIZE], unsigned which) {
    const uint8_t *p = nacp + ALTERNATIVES_AT, *entry = p + 8 + 16 * (size_t)which;
    if (which >= ALTERNATIVES || which >= p[8 + 16 * ALTERNATIVES] || !p[which]) return 0;
    return entry[8] | (uint32_t)entry[9] << 8;
}

uint32_t nacpPrograms(const uint8_t nacp[NACP_SIZE]) {
    const uint8_t *p = nacp + PROGRAMS_AT;
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
