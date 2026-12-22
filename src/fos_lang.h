/* fos_lang.h: the film OS in the languages the cameras have.
 *
 * Every text the film OS shows is written in English where it is drawn, and looked up in the chosen
 * language on its way to the screen:
 *
 *     fos_text(cv, &fos_font_md, x, y, T("Load film"), ...);
 *     static const char *const names[] = { N_("Small"), N_("Medium"), N_("Large") };   ... T(names[i])
 *
 * T is the text in the chosen language, or the text itself where that language has none (English has
 * none at all). N_ only marks a text that is translated later, where T cannot stand (an initialiser).
 * tools/i18n/extract.py reads both out of the sources, and cardtest fails when a language file
 * (lang/<code>.txt) lacks one of them.
 *
 * A language is one file on the card, ML/DATA/LANG/<FILE>.BIN (tools/i18n/pack.py makes it from
 * lang/<code>.txt): its texts, and the letters they need that the fonts do not have, drawn for each
 * text font (fos_gfx.h, struct fos_ext). Scripts that need more than one letter after another - Thai
 * with its stacked marks, Arabic with its joined letters - are shaped when the file is made: each
 * Thai letter's marks are one drawn sign that follows it, each Arabic letter is the form it takes
 * where it stands, so the camera still only puts one sign after another. Arabic runs right to left:
 * its file says so, and fos_text draws a line of it in the order it is seen (fos_gfx.c, rtl_visual). */

#ifndef _fos_lang_h_
#define _fos_lang_h_

#include <stdint.h>

/* The languages, in the order of Canon's own menu. A setting keeps a language as its place here + 1
 * (0 is Auto, the camera's own): add at the end, never reorder. */
#define FOS_LANGS(X) \
    X(EN,   "en",    "English") \
    X(DE,   "de",    "German") \
    X(FR,   "fr",    "French") \
    X(NL,   "nl",    "Dutch") \
    X(DA,   "da",    "Danish") \
    X(PT,   "pt",    "Portuguese") \
    X(FI,   "fi",    "Finnish") \
    X(IT,   "it",    "Italian") \
    X(UK,   "uk",    "Ukrainian") \
    X(NO,   "no",    "Norwegian") \
    X(SV,   "sv",    "Swedish") \
    X(ES,   "es",    "Spanish") \
    X(EL,   "el",    "Greek") \
    X(RU,   "ru",    "Russian") \
    X(PL,   "pl",    "Polish") \
    X(CS,   "cs",    "Czech") \
    X(HU,   "hu",    "Hungarian") \
    X(RO,   "ro",    "Romanian") \
    X(TR,   "tr",    "Turkish") \
    X(AR,   "ar",    "Arabic") \
    X(TH,   "th",    "Thai") \
    X(ZHCN, "zh-CN", "Chinese (Simplified)") \
    X(ZHTW, "zh-TW", "Chinese (Traditional)") \
    X(KO,   "ko",    "Korean") \
    X(JA,   "ja",    "Japanese")

#define FOS_LANG_ENUM(id, code, english) FOS_LANG_##id,
enum { FOS_LANGS(FOS_LANG_ENUM) FOS_NLANG };

#define FOS_LANG_DIR "ML/DATA/LANG/"

/* the text in the chosen language; the text itself where the language has none */
const char *fos_tr(const char *text);
#define T(text)  fos_tr(text)
#define N_(text) text
/* one of a pair by a count, as English has it: TN(n, N_("%d frame"), N_("%d frames")). A language
 * with more forms than two words the second so that it holds for every count ("Frames: %d") */
#define TN(n, one, many) fos_tr((n) == 1 ? (one) : (many))

/* The language's file, read from the card and taken into use: 1. 0 when it is missing, damaged or
 * there is no memory for it: English then, and fos_lang_now says so. lang is a FOS_LANG_. English
 * has a file too (the other languages' names in their own letters, nothing else) and does without. */
int fos_lang_set(int lang);
int fos_lang_now(void);

/* a file's contents, checked and taken into use (blob stays the caller's, and must outlive it): for
 * fos_lang_set, and for the tests that hand it damaged ones. size bytes at a 4-byte boundary */
int fos_lang_load(const uint8_t *blob, int size);
void fos_lang_none(void);

/* a language's name for the list in Settings: in its own letters where the chosen language's file
 * has them drawn, in English otherwise; and its code ("zh-CN") and its file's name ("ZHCN") */
const char *fos_lang_name(int lang);
const char *fos_lang_code(int lang);
const char *fos_lang_file(int lang);

/* 1 while the chosen language runs right to left */
int fos_lang_rtl(void);

#endif
