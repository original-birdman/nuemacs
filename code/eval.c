/*      eval.c
 *
 *      Expression evaluation functions
 *
 *      written 1986 by Daniel Lawrence
 *      modified by Petri Kutvonen
 */

#include <stdio.h>
#include <sys/utsname.h>
#include <stddef.h>
#include <strings.h>
#include <math.h>
#include <errno.h>
#include <fenv.h>
#include <limits.h>
#if __sun
#include <alloca.h>
#endif
#include <sys/ioctl.h>

#define EVAL_C

#include "estruct.h"
#include "edef.h"
#include "efunc.h"
#include "evar.h"
#include "line.h"
#include "utf8.h"
#include "util.h"
#include "version.h"
#include "idxsorter.h"

#if RANDOM_SEED
#include <sys/types.h>
#include <unistd.h>
#endif
static int seed;

/* We now want all uemacs "macro integers" to be 64-bit. */

/* ue_atoi
 * These allows the integer to be expressed in hex ("0x"), octal (0..)
 * or decimal.
 * Replaced with a simple #define macro.
 * If assigning to an int, use ue_atoi
 * If assigning to a long, use ue_atol (long and long long are the same)
 */
#define ue_atoi(ustr) ((int)strtol(ustr, NULL, 0))
#define ue_atol(ustr) (strtol(ustr, NULL, 0))

/* This is an ASCII to INT function that checks that it was actually
 * given a number (and nothing else).
 * If it wasn't, or some other error is found, the result is INT_MIN.
 */
static int val_atoi(const char *ustr) {
    if (*ustr == '\0') return INT_MIN;  /* No empty strings */
    char *xs;
    errno = 0;
    long res = strtol(ustr, &xs, 0);
    if (errno == ERANGE) res = INT_MIN;
    if (*xs) res = INT_MIN;
    if (res < INT_MIN) res = INT_MIN;
    if (res > INT_MAX) res = INT_MIN;
    return (int)res;
}

/* set_col_unicode()
 * set a Unicode value (*var2set) from the text given in tdb
 * The text can either be the literal character or a numeric representation
 * of it, such as 0x22EF(⋯) or 36 ($).
 * Any numeric value must be >0 and <= MAX_UNICODE_CHAR (0 is not allowed
 * as a value unless it is included in also_allow, as it is used to pad
 * a double-width char and setting it here might by-pass or interfere with
 * that or a remapping to the $nodisplay value).
 * It must also NOT be a high or low-surrogate (which is UTF16 stuff).
 * check_width is an array to limit the character width of the Unicode
 * character. if it is NULL then any is allowed.
 * also_allow[] is an array of integer values which are also allowed
 * (expected to be some small magnitude number, -1, 0 etc.).
 * If it is NULL there are none.
 * If it is not NULL then it must be an int array of those values terminated
 * by INT_MIN.
 * Both check_width and also_allow must have a INT_MIN at the end to
 * indicate the end of the array.
 *
 * NOTE! that we check for a number first, so:
 *  set $var 5
 * will set $var to U+0005, not the digit 5 in ASCII.
 * To set it to "5" you need:
 *  set $var 0x35
 * or
 *  set $var &asc 5
 */
static int set_col_unicode(db *tdb, int *var2set, int check_width[],
     int also_allow[]) {
/* Check for an empty string here too.
 * val_atoi() would return INT_MIN, but then we'd look for a character
 * instead, so would still need to test the length.
 */
    if (dbp_len(tdb) == 0) return FALSE;
    int ok2set = FALSE;
    unicode_t uc = val_atoi(dbp_val(tdb));
/* If this was not a number, was it a single character? */
    if (uc == INT_MIN) {                    /* Not a number */
        int nb = utf8_to_unicode(dbp_val(tdb), 0, dbp_len(tdb), &uc);
        if (nb == dbp_len(tdb)) {           /* Single character */
            ok2set = TRUE;
        }
    }
    else {          /* Was a number - but was it valid? */
        if ((uc > 0) && (uc <= MAX_UNICODE_CHAR) &&
             ((uc < 0xD800) || (uc > 0xDFFF))) {    /* Not a surrogate */
            ok2set = TRUE;
        }
    }

/* If we do have a Unicode character, is it an allowed width? */
    if (ok2set && check_width) {
        int cw = utf8char_width(uc);
        ok2set = FALSE;
        for (int i = 0; check_width[i] != INT_MIN; i++) {
            if (cw == check_width[i]) {
                ok2set = TRUE;
                break;
            }
        }
    }

/* Are we allowing some special cases? */
    if (!ok2set && also_allow) {
        for (int i = 0; also_allow[i] != INT_MIN; i++) {
            if (uc == also_allow[i]) {
                ok2set = TRUE;
                break;
            }
        }
    }

    if (ok2set) *var2set = uc;
    return ok2set;
}

/* ue_itoa:
 *      integer to ascii string.......... This is too
 *      inconsistent to use the system's
 *      Actually, this is no longer true...
 *
 * int i;               integer to translate to a string
 */
#define INTWIDTH        sizeof(ue64I_t) * 3
const char *ue_itoa(ue64I_t i) {
    static char result[INTWIDTH+1];     /* Enough for resulting string */

    sprintf(result, "%lld", i);
    return result;
}


/* Return the contents of the first item in the kill buffer
 */
static void getkill(dbp_dcl(kval)) {
    dbp_set(kval, "");      /* default: no kill buffer....just null string */
    if (kbufh[0] != NULL) { /* else, copy in the contents...all of it */
        struct kill *kp = kbufh[0];
        while (kp != NULL) {
            int nb;
            if (kp->d_next == NULL) nb = kused[0];
            else                    nb = KBLOCK;
            char *sp = kp->d_chunk;
            dbp_appendn(kval, sp, nb);
            kp = kp->d_next;
        }
    }
    return;
}

/* A user-settaable environment variable allowing the user to define
 * the initial sorting for a directory display.
 * The user may give up to 5 settings, 1-char for each.
 */
#define MAX_SD_OPTS 5
static char showdir_opts[MAX_SD_OPTS+1] = "";

/* User variables. External as used by completion code in input.c */

#define MAXVARS 64
char *uvnames[MAXVARS+1];

/* This bit is internal. We keep a separate list of the names (uvnames)
 * We need one more than MAXVARS to keep an empty sentinel value at the
 * end of the list for sort_user_var(uvnames) and del_simple_var (uv)  code.
 */
static db new_db = db_buf_initval;
static struct simple_variable uv[MAXVARS+1];

/* Initialize the user variable list.
 * +1 as we want a sentinel value at the end.
 */
void varinit(void) {
    for (int i = 0; i < MAXVARS+1; i++) {   /* Initialize the +1 as well */
        uv[i].value = new_db;
        uv[i].name[0] = 0;
    }
/* Take advantage of this initialization call */
#if RANDOM_SEED
    seed = abs(getpid());   /* abs() in case of overflow to -ve */
#else
    seed = 0;
#endif
}

/* SORT ROUTINES
 * Some parts are external for use by completion code in input.c
 */

static int *next_envvar_index;

/* env var ($...) sorting */

void init_envvar_index(void) {
    struct fields fdef;

/* Index to lookup environment variables by name */

    fdef.offset = offsetof(struct evlist, var);
    fdef.type = 'S';
    fdef.len = 0;

/* Set values for binary chop */

    evl_info.bp = evl;
    evl_info.nelem = ARRAY_SIZE(evl);
    evl_info.ip = Xmalloc((size_t)(evl_info.nelem+1)*sizeof(int));
    evl_info.esize = sizeof(struct evlist);
    evl_info.offs = offsetof(struct evlist, var);
    idxsort_fields((char *)evl, evl_info.ip,
          sizeof(struct evlist), evl_info.nelem, 1, &fdef);

/* We want to step through this one, so need a next index too */
    next_envvar_index = Xmalloc((size_t)(evl_info.nelem+1)*sizeof(int));
    make_next_idx(evl_info.ip, next_envvar_index, evl_info.nelem);

/* Also provide a user_function (&...) index */

    fdef.offset = offsetof(struct user_function, f_name);

/* Set values for binary chop */

    ufc_info.bp = funcs;
    ufc_info.nelem = ARRAY_SIZE(funcs);
    ufc_info.ip = Xmalloc((size_t)(ufc_info.nelem+1)*sizeof(int));
    ufc_info.esize = sizeof(struct user_function);
    ufc_info.offs = offsetof(struct user_function, f_name);
    idxsort_fields((char *)funcs, ufc_info.ip,
          sizeof(struct user_function), ufc_info.nelem, 1, &fdef);

    return;
}

/* A function to allow you to step through the index in order.
 * For each input index, it returns the next one.
 * If given -1, it will return the first item and when there are no
 * further entries it will return -1.
 * If the index is out of range it will return -2.
 */
int nxti_envvar(int ci) {
    if (ci == -1) return evl_info.ip[0];
    if ((ci >= 0) && (ci < evl_info.nelem)) {
        int ni = next_envvar_index[ci];
        if (ni >= 0) return ni;
        return -1;
    }
    return -2;
}

/* User var (%...) sorting. Different - just build a sorted name array
 * of the names which exist.
 * We don't actually need the values for cmplt_name_or_var() in input.c
 * NOTE that this is just a sort of the names - the actual data in uv
 * is still unsorted.
 */
static int n_uvn;
static int user_var_sorted = FALSE;
void sort_user_var(void) {
    if (user_var_sorted) return;
    n_uvn = 0;
    for (int i = 0; i < MAXVARS; i++) { /* Only MAXVARS values can be used */

/* When user vars are deleted (del_simple_var) the remaining ones are
 * moved to fill in the gap. So a null name is always the end of the list.
 */
        if (uv[i].name[0] == '\0') break;

/* Need to add this one into uvnames in alphabetic order and push any
 * followers down.
 */
        char *toadd = uv[i].name;
        for (int j = 0; j < n_uvn; j++) {
            if (strcmp(toadd, uvnames[j]) >= 0) continue;
            char *xp = uvnames[j];
            uvnames[j] = toadd;
            toadd = xp;
        }
        uvnames[n_uvn] = toadd;
        uvnames[++n_uvn] = NULL;
    }
    user_var_sorted = TRUE;
    return;
}

/* Simple function to get the index of the next name.
 * Just advance by one if there is a further entry.
 */
int nxti_usrvar(int ci) {
    ci++;
    if (ci >= 0 && ci < n_uvn) return ci;
    return -1;
}

/* Entry point for name and var completion.
 * These are very similar.
 * In particular they both look through sorted values by index.
 * The values are all char* items within a structure.
 *
 * NOTE that this works out where an item would need to be inserted
 * (-1 if it would need to be after the last element).
 * It returns multiple bits of info via a structuyre, so tha the caller
 * can also work out whether the item is actually there and, if so,
 * where.
 *
 * Called via start_item()
 */
struct bc_res *start_item(const char *look4, const struct bc_info *dp) {

    static struct bc_res bci;

    int low = 0;
    int high = dp->nelem - 1;
    int test = 0;

    bci.test_res = 0;

/* Since we will never call this routine for an empty index the loop
 * will always be entered and te will get a value.
 * So use this declaration to avoid compiler warnings about "may be
 * used uninitialized".
 */
    const char **te = te;
    const char *bp = dp->bp + dp->offs;
    while (low <= high) {
        test = (low + high)/2;
        te = (const char **)(bp + (dp->ip[test]*dp->esize));
        bci.test_res = strcmp(look4, *te);
        if (bci.test_res < 0) high = test - 1;
        else if (bci.test_res == 0) break;
        else low = test + 1;
    }
    if (*te) bci.last_ctest = *te;
    else     bci.last_ctest = NULL;

/* Now need to find out what the last test was.
 * If bci.test_res < 0 then what we are looking for is before the test item,
 * which is OK, as it could be the start of it.
 * If bci.test_res == 0 then we found the exact match and again that is the
 * correct place to start.
 * But if bci.test_res > 0 then what we are looking at is beyond the test item
 * so cannot even be the start of it. So increment test to the next item.
 * Then, if we have gone beyond the array extent then we can't stem-match
 * anything, so return -1 (which will stop us even entering the linear
 * search loop).
 */
    if (bci.test_res > 0) test++;
    if (test >= dp->nelem) bci.idx = -1;
    else                    bci.idx =  dp->ip[test];
    return &bci;
}

/* Entry point for binary chop on function addresses.
 * Used by getbyfnc() (in bind.c) and func_info() (in names.c).
 * Since we might have multiple values with the same key AND that key
 * is a pointer, not a char*, we can't use the start_check_at() code
 * via start_item() here.
 * We have to return the first (lowest) item as there may be multiple
 * matches, or -1 if no match is found.
 */
int start_func_item(fn_t func, const struct bc_info *dp) {

    int first = 0;
    int last = dp->nelem - 1;
    int test;

    char *bp = dp->bp + dp->offs;
    while (first != last) {
        test = (first + last)/2;
/* We cast things to void* to stop Clang warning about ordered comparison
 * of function pointers (-Wordered-compare-function-pointers).
 * It's fine here.
 */
/* If test is too low, so try from test + 1 ... */
        if ((void*)*((fn_t *)(bp + (dp->ip[test]*dp->esize))) < (void*)func)
             first = test + 1;
/* ... or test is at or beyond start, so set last here */
        else last = test;
    }
    if (*((fn_t *)(bp + (dp->ip[first]*dp->esize))) != func) return -1;
    return first;
}

/* Convert a string to a numeric logical
 * Used by exec.c
 *
 * char *val;           value to check for stol
 */
int stol(const char *val) {
/* check for logical values */
    if (val[0] == 'F') return FALSE;
    if (val[0] == 'T') return TRUE;

/* check for numeric truth (!= 0) */
    return (ue_atoi(val) != 0);
}

/* Numeric logical to string logical
 *
 * int val;             value to translate
 *
 * Replaced with a simple #define macro
 */
#define ltos(v) ((v)? truem: falsem)

/* Make a string lower case
 * Internal to this routine - only needs to handle ASCII as it is only
 * used for the function names defined for this code.
 *
 * char *str;           string to lower case
 */
static char *mklower(char *str) {
    for (char *sp = str; *sp; sp++) {
        if ('A' <= *sp && *sp <= 'Z') *sp |= 0x20;
    }
    return str;
}

/* Find pattern within source.
 * Returns grapheme index of the start, or 0.
 *
 * char *source;        source string to search
 * char *pattern;       string to look for
 */
static int strindex(const char *source, const char *pattern) {
    if (pattern[0] == '\0') return 0;
    const char *locp = strstr(source, pattern);
    int res;
    if (!locp) res = 0; /* Not found */
/* For a non-zero result, convert to graphemes */
    else res = glyphcount_utf8_array(source, (int)(locp - source)) + 1;
    return res;
}

/* Find the last pattern within source.
 * Returns grapheme index of the start, or 0.
 *
 * char *source;        source string to search
 * char *pattern;       string to look for
 */
static int rstrindex(const char *source, const char *pattern) {
    if (pattern[0] == '\0') return 0;

/* We keep trying from one past where the last match matched
 * until we fail.
 */
    const char *locp = source - 1;
    const char *lastp = NULL;
/* () around assigment used for result. */
    while((locp = strstr(locp+1, pattern))) lastp = locp;
    int res;
    if (!lastp) res = 0;    /* Not found */
/* For a non-zero result, convert to graphemes */
    else res = glyphcount_utf8_array(source, (int)(lastp - source)) + 1;
    return res;
}

/* FreeBSD (cclang) doesn't have strndupa(), so make our own....
 * ...or rather copy the GCC definition from string.h.
 * If anything has strndupa as something other than a #define
 * this logic will need to be changed.
 */
#ifndef strndupa
 #define strndupa(s, n)                             \
  (__extension__                                    \
    ({                                              \
      const char *__old = (s);                      \
      size_t __len = (n);                           \
      char *__new = __builtin_alloca (__len + 1);   \
      __new[__len] = '\0';                          \
      memcpy (__new, __old, __len);                 \
    }))
#endif

/* Filter a string through a translation table
 *
 * char *source;        string to filter
 * char *lookup;        characters to translate
 * char *trans;         resulting translated characters
 *
 * This version now works on graphemes, and if the trans list
 * is shorter than the lookup list then the "trailing" matches
 * from lookup result in removals from the result.
 * Although the mapping is by grapheme, the actual string
 * replacing is done as utf8-bytes.
 * There is no Unicode EQUIV ability here...
 */
struct map_table {
    union { char c; char *utf8; } from;
    union { char c; char *utf8; } to;
    int fr_len;
    int to_len;
};

static db_bufdef(xlres);
static const char *xlat(const char *source, const char *lookup,
     const char *trans) {

/* There cannot be more mappings than the number of bytes in the lookup.
 * So allocate a table of that size now.
 */
    int llen = istrlen(lookup);
    int tlen = istrlen(trans);
/* Since we have no idea how large llen is, don't use teh stack for this
 * So we need to free mtp as we exit.
 */
    struct map_table *mtp = Xmalloc((size_t)llen*sizeof(struct map_table));

/* Walk along lookup and trans filling in the mappings.
 * If we run out of trans, we mark them as removals.
 * If there is any trans left when we run out of lookup, it's an
 * error.
 */
    const char *lp = lookup;
    const char *tp = trans;
    struct map_table *wmtp = mtp;
    int mtlen = 0;
    while (*lp) {
        struct grapheme gph;
        int used;

/* Build the next lookup grapheme.
 * We're not actually interested in its Unicode value(s), Just how many
 * bytes (chars) it uses. So don't allocate any extended bits.
 */
        used = build_next_grapheme(lp, 0, llen, &gph, 1);
        if (used == 1) {
            wmtp->from.c = *lp;
            wmtp->fr_len = 1;
        }
        else {
/* strndupa uses alloca, so no need for us to free() */
            wmtp->from.utf8 = strndupa(lp, (size_t)used);
            wmtp->fr_len = used;
        }
        lp += used;
        llen -= used;
/* Build the next trans grapheme.
 * We're not actually interested in its Unicode value(s), Just how many
 * bytes (chars) it uses.
 */
        if (!*tp)
            wmtp->to_len = 0;
        else {
            used = build_next_grapheme(tp, 0, tlen, &gph, 1);
            if (used == 1) {
                wmtp->to.c = *tp;
                wmtp->to_len = 1;
            }
            else {
                wmtp->to.utf8 = strndupa(tp, (size_t)used);
                wmtp->to_len = used;
            }
            tp += used;
            tlen -= used;
        }
/* Advance to next map_table entry and count how many we have */
        wmtp++;
        mtlen++;
    }

/* Out of lookup - check that trans has run out too... */
    if (*tp) {
        mlforce(0, "Translation table longer than lookup table.");
        db_set(xlres, "ERROR");
        goto free_and_exit;
    }

/* Now copy the source to the result, mapping any matching bytes/strings */

    const char *sp = source;
    db_clear(xlres);    /* Empty at start */
    while (*sp) {
        int ri = -1;    /* No matching index - yet */
        for (int i = 0; i < mtlen; i++) {
            if (mtp[i].fr_len == 1) {
                if (mtp[i].from.c == *sp) {
                    ri = i;
                    break;
                }
            }
            else {
                if (strncmp(sp, mtp[i].from.utf8, (size_t)mtp[i].fr_len) == 0) {
                    ri = i;
                    break;
                }
            }
        }
        if (ri >= 0) {  /* We found a match, so lookup the translation */
            switch(mtp[ri].to_len) {
            case 0:         /* Remove from output */
                break;
            case 1:
                db_addch(xlres, mtp[ri].to.c);
                break;
            default:
                db_appendn(xlres, mtp[ri].to.utf8, mtp[ri].to_len);
            }
            sp += mtp[ri].fr_len;
        }
        else            /* Just copy the source byte to the result */
            db_addch(xlres, *sp++);
    }
free_and_exit:
    Xfree(mtp);
    return db_val(xlres);
}

/* ptt_expand
 * A function to expand the given string with ptt handling.
 * This expects to be given a single lookup item as it ONLY
 * expands for the final character.
 * Meant for use by test scripts, but might have other uses as
 * a lookup method?
 */
static db_bufdef(pttres);
static const char *ptt_expand(db *str) {
    struct buffer *bp;

/* If there is no active PTT, return the given text */

    if (!(curbp->b_mode & MDPHON)) {
        db_copy(pttres, str);
        return db_val(pttres);
    }

/* The work is done by creating a new temporary buffer, placing the string
 * in it, removing the final char(grapheme), then calling ptt_handler to
 * add the final char and returning the buffer contents as the result.
 * ptt_handler() has to set no_newline_in_pttex to indicate whether the
 * final newline is valid.
 */
    if ((bp = bfind("//ptt_expander", TRUE, BFINVS)) == NULL) {
        return errorm;
    }
    bclear(bp);                 /* Ensure empty */
    struct buffer *sbp = curbp; /* save the old buffer */
    swbuffer(bp, 0);
    bp->b_mode = curbp->b_mode; /* Set mode to my original mode */

/* Any ptt handling will happen when the last Unicode character arrives
 * as that is how text arrives you cannot type a multi-uchar grapheme
 * as a single entity)
 * So we need to remove the final Unicode char (NOGT grapheme!), insert
 * what we have left, then add the removed char using the ptt_handler()
 * We currently have utf8.
 */

    int offs = prev_utf8_offset(dbp_val(str), dbp_len(str), FALSE);
    if (offs < 0) return db_val(pttres);    /* ?? */
    char *final_unicodep = strdupa(dbp_val(str)+offs);  /* Copy final char */
    dbp_truncate(str, offs);
    linstr(dbp_val(str));       /* Add what is left of string */
    unicode_t fuc;
    (void)utf8_to_unicode(final_unicodep, 0, 4, &fuc);
    ptt_handler(fuc, FALSE);    /* Add final char using handler */

/* Allow for the expansion being multi-line */

    db_set(pttres, "");
    for (struct line *lp = lforw(curbp->b_linep); lp != curbp->b_linep;
         lp = lforw(lp)) {
        db_appendn(pttres, ltext(lp), lused(lp));
        db_addch(pttres, '\n');
     }

/* Is the final newline really part of the expansion? */
    if (no_newline_in_pttex) {  /* Remove it */
        db_setcharat(pttres, db_len(pttres)-1, '\0');
    }
    swbuffer(sbp, 0);
    return db_val(pttres);
}

static db_bufdef(tfmt);
static db_bufdef(tres);
static db_bufdef(atoken);
static void dbp_uesprintf(dbp_dcl(ds), dbp_dcl(tmpl), ...) {
    unicode_t c;                /* current char in format string */

    dbp_clear(ds);
    int bytes_togo = dbp_len(tmpl);
    const char *fmt  = dbp_val(tmpl);
    while (bytes_togo > 0) {
        int n_bytes = utf8_to_unicode(fmt, 0, bytes_togo, &c);
        bytes_togo -= n_bytes;

/* Not %, or no further arg, so just append it to the result */

        if (c != '%') {
            dbp_appendn(ds, fmt, n_bytes);
            fmt += n_bytes;
            continue;
        }

        fmt += n_bytes;                 /* Advance to next byte */
        if (bytes_togo <= 0) goto exit; /* Run out of format string!! */

/* %% is a literal % */

        if (*fmt == '%') {
            dbp_addch(ds, '%');
            continue;
        }

/* We now need to get the format character for the %.
 * This may be preceded by m.n, where any of the 3 parts may be absent
 * (although if the . is absent, there is only m).
 * Since all we are looking for is ASCII we can do this byte-wise.
 * We just continue looking along the format string.
 *
 * The TMPL_CHAR order is important. It is:
 *  int, unsigned, double, char, str, ptr
 * The latter isn't of any practical use, but is a valid conversion char
 */
#define TMPL_CHAR "diouxXeEfFgGaAcsp"
        const char *st_fmt = fmt - 1;   /* Remember the starting % */
        while(bytes_togo) {
            const char *tc_pos = strchr(TMPL_CHAR, *fmt);
            fmt++;
            bytes_togo--;
            if (!tc_pos) continue;  /* Not a template character */

            int nb = (int)(fmt - st_fmt);   /* Allows for a NULL */
            db_clear(tfmt);
            db_appendn(tfmt, st_fmt, nb);

/* Get what to format. */
            if (macarg(&atoken) != TRUE) goto exit;
            if (*tc_pos == 's') {
/* If this is an s we have to treat it as a special case, for NULs.
 * So have to handle any m.n formatting ourself.
 * m controls padding.
 * n controls how much to append.
 */
                db_deleten_at(tfmt, 1, db_len(tfmt) - 1);
                db_deleten_at(tfmt, 1, 0);
                int mf = db_len(atoken);
                int nf = db_len(atoken);
                if (db_len(tfmt) > 0) {
                    char *editable = strdupa(db_val(tfmt));
/* strsep(), as strtok() doesn't handle empty fields(!) */
                    char *tok = strsep(&editable, ".");
                    mf = ue_atoi(tok);
                    tok = strsep(&editable, ".");
                    if (tok) {
                        int poss = ue_atoi(tok);
                        if (poss < nf) nf = poss;
                    }
                }
                int p_width = db_len(atoken);
                if (nf < p_width) p_width = nf;
                int pad = abs(mf) - p_width;
                if (mf < 0) while (pad--) dbp_addch(ds, ' ');
                dbp_appendn(ds, db_val(atoken), p_width);
                if (mf > 0) while (pad--) dbp_addch(ds, ' ');
            }
            else {          /* "Normal" case */
/* We have the conversion type in *tc_pos.
 * So we need to use that to figure out how to convert the text we
 * have been sent to convert it to a numeric value that can be sent to
 * db_sprintf.
 * The arg text must be a C-string and the result (tres) will be too.
 */
                if (*tc_pos == 'p') {   /* Not useful...but valid option */
                    db_sprintf(tres, db_val(tfmt), db_val(atoken));
                }
                else if (*tc_pos == 'c') {
                    db_sprintf(tres, db_val(tfmt), db_charat(atoken, 0));
                }
                else {
/* Check in reverse order of presence in TMPL_CHAR */
                    if (tc_pos >= &TMPL_CHAR[6]) {       /* Doubles */
                        double dv = strtod(db_val(atoken), NULL);
                        db_sprintf(tres, db_val(tfmt), dv);
                    }
                    else if (tc_pos >= &TMPL_CHAR[2]) {  /* Unsigned */
                        unsigned long long uv =
                              strtoull(db_val(atoken), NULL, 10);
                        db_sprintf(tres, db_val(tfmt), uv);
                    }
                    else {                              /* Must be signed */
                        long long lv = strtoll(db_val(atoken), NULL, 10);
                        db_sprintf(tres, db_val(tfmt), lv);
                    }
                }
/* Append this result */
                dbp_append(ds, db_val(tres));
            }
            break;
        }
    }
exit:
    return;
}

/* Evaluate a function.
 *
 * @fname: name of function to evaluate.
 *
 * The code can either write into retval then goto exit or write
 * directly into res (if there might be NULs around) then goto set_exit.
 *
 */
static void gtfun(dbp_dcl(res), const char *fname) {
    char lfname[4];         /* What we lookup */
    int fnum;               /* index to function to eval */
    int status;             /* status */
    const char *tsp;        /* Temporary string pointer */
    db_bufdef(arg1);        /* Value of first argument */
    db_bufdef(arg2);        /* Value of second argument */
    db_bufdef(arg3);        /* Value of third argument */
    const char *retval;     /* Value to return */
    struct mstr csinfo;     /* Casing info structure */
    ue64I_t int1, int2 = 0;

/* Look the function up in the function table */
    strncpy(lfname, fname, 4);
    lfname[3] = 0;          /* only first 3 chars significant */
    mklower(lfname);        /* and let it be upper or lower case */
    struct bc_res *tp = start_item(lfname, &ufc_info);
    if (tp->test_res == 0) {
        fnum = tp->idx;
    }
    else {  /* Return errorm on a bad reference */
        retval = errorm;
        goto exit;
    }

/* Retrieve the required arguments */

    do {
        enum function_type ft = funcs[fnum].f_type;
        if (ft == NILNAMIC) {
            status = TRUE;
            break;
        }
        if ((status = macarg(&arg1)) != TRUE) break;
        if (ft == MONAMIC) break;
        if ((status = macarg(&arg2)) != TRUE) break;
        if (ft == DINAMIC) break;
        if ((status = macarg(&arg3)) != TRUE) break;
    } while(0);     /* A 1-pass loop */
    if (status != TRUE) {
        retval = errorm;
        goto exit;
    }

/* And now evaluate it!
 * The switch statements are grouped by functionality type so they
 * can share the initial arg1/(arg2/arg3 conversions.
 */
    enum uf_val tag = funcs[fnum].tag;  /* Useful for internal switches */
    switch(funcs[fnum].tag) {       /* enum checks all values are handled */

/* Integer arithmetic*/
    case UFADD:
    case UFSUB:
    case UFTIMES:
    case UFDIV:
    case UFMOD: {
        int2 = ue_atol(db_val(arg2));
        if ((tag == UFDIV) || (tag == UFMOD)) {
            if (int2 == 0) {        /* An "illegal" case for integer maths */
                retval = "ZDIV";
                goto exit;
            }
            if (int2 == LONG_MIN) { /* This is not OK either */
                retval = "UNDEFINED";
                goto exit;
            }
        }
    }   /* Falls through */
    case UFNEG:
    case UFABS: {
        int1 = ue_atol(db_val(arg1));
        if ((tag == UFNEG) || (tag == UFABS)) {
            if (int1 == LONG_MIN) {  /* Not OK for these */
                retval = "UNDEFINED";
                goto exit;
            }
        }
        switch(tag) {
        case UFADD:   retval = ue_itoa(int1 + int2); break;
        case UFSUB:   retval = ue_itoa(int1 - int2); break;
        case UFTIMES: retval = ue_itoa(int1 * int2); break;
        case UFDIV:   retval = ue_itoa(int1 / int2); break;
        case UFMOD:   retval = ue_itoa(int1 % int2); break;
        case UFNEG:   retval = ue_itoa(-int1); break;
        default: /* UFABS */    retval = ue_itoa(llabs(int1));
        }
        goto exit;
    }

/* Logical operators */
    case UFEQUAL:
    case UFLESS:
    case UFGREATER: {
        int1 = ue_atol(db_val(arg1));
        int2 = ue_atol(db_val(arg2));
        switch(tag) {
        case UFEQUAL:   retval = ltos(int1 == int2); break;
        case UFLESS:    retval = ltos(int1 < int2); break;
        default:        retval = ltos(int1 > int2);     /* UFGREATER */
        }
        goto exit;
    }
    case UFAND:
    case UFOR: {
        int2 = stol(db_val(arg2));      /* Falls through */
    case UFNOT:
        int1 = stol(db_val(arg1));
        switch(tag) {
        case UFNOT: retval = ltos(int1 == FALSE); break;
        case UFAND: retval = ltos(int1 && int2); break;
        default:    retval =  ltos(int1 || int2);   /* UFOR */
        }
        goto exit;
    }

/* Bitwise functions */
    case UFBAND:
    case UFBOR:
    case UFBXOR: {
        int2 = ue_atol(db_val(arg2));   /* Falls through */
    case UFBNOT:
    case UFBLIT:
        int1 = ue_atol(db_val(arg1));
        switch(tag) {
        case UFBAND:    retval = ue_itoa(int1 & int2); break;
        case UFBOR:     retval = ue_itoa(int1 | int2); break;
        case UFBXOR:    retval = ue_itoa(int1 ^ int2); break;
        case UFBNOT:    retval = ue_itoa(~int1); break;
        default:        retval = ue_itoa(int1); /* UFBLIT */
        }
        goto exit;
    }

/* String functions */
    case UFCAT:
        dbp_copy(res, &arg1);
        dbp_appendn(res, db_val(arg2), db_len(arg2));
        goto set_exit;

/* There is some similarity between the beginning and ending of
 * &lef, &rig and &mid, so code for that.
 * The count is now in graphemes, not bytes.
 */
    case UFLEFT:
    case UFRIGHT:
    case UFMID:
    case UFTAIL: {
        const char *rp; /* Where the return value starts */
        int offs;       /* Eventually, how much to return */
        int inbytes = istrlen(db_val(arg1));
        int gph_count = ue_atoi(db_val(arg2));
        if (gph_count <= 0) {
            retval = "";
            goto exit;
        }

/* Now the call-specific bits
 * For UFLEFT and UFMID we need to count from start of the string.
 * UFLEFT needs us to go just beyond the last char, but UFMID needs us
 * end up just before it.
 */
        switch(tag) {
        case UFLEFT:
        case UFMID: {
            int reloop = FALSE;
            if (tag == UFMID) {
                gph_count--;    /* So we get start pos... */
                reloop = TRUE;  /* ...and run through loop twice */
            }

/* Now we step over the chars.
 * For UFMID we then set things up to run again the scan again
 * continuing from, and remembering, where we reached on the first pass.
 */
            rp = db_val(arg1);
            offs = 0;
            while (1) {
                while (gph_count--) {
                    int next_offs = next_utf8_offset(rp, offs, inbytes, TRUE);
                    if (next_offs < 0) break;   /* No bytes left */
                    offs = next_offs;
                }
                if (!reloop) break;
/* Set things up for UFMID's second pass through the loop */
                reloop = FALSE;     /* Only reloop once */
                rp = db_val(arg1) + offs;   /* What we have left */
                offs = 0;
                gph_count = ue_atoi(db_val(arg3));  /* How much to get */
                if (gph_count <= 0) {
                    retval = "";
                    goto exit;
                }
            }
            break;
        }
/* The UFRIGHT scan runs backwards... */
        case UFRIGHT: {
            offs = inbytes;     /* Start at other end */
            while (gph_count--) {
                offs = prev_utf8_offset(db_val(arg1), offs, TRUE);
                if (offs == 0) break;   /* No bytes left */
            }
            rp = db_val(arg1)+offs;
            offs = inbytes - offs;
            break;
        }
        default: {      /* i.e. UFTAIL */
            offs = 0;
            gph_count--;    /* So we get start pos... */
            while (gph_count--) {
                int next_offs = next_utf8_offset(db_val(arg1), offs,
                     inbytes, TRUE);
                if (next_offs < 0) break;   /* No bytes left */
                offs = next_offs;
            }
            rp = db_val(arg1)+offs;         /* offs cannot be -ve here */
            offs = inbytes - offs;
        }
        }
        dbp_setn(res, rp, offs);
        goto set_exit;
    }

    case UFSEQUAL:
        retval = ltos(strcmp(db_val(arg1), db_val(arg2)) == 0);
        goto exit;
    case UFSLESS:
        retval = ltos(strcmp(db_val(arg1), db_val(arg2)) < 0);
        goto exit;
    case UFSGREAT:
        retval = ltos(strcmp(db_val(arg1), db_val(arg2)) > 0);
        goto exit;
    case UFLENGTH:
        retval = ue_itoa(glyphcount_utf8_array(db_val(arg1), db_len(arg1)));
        goto exit;
    case UFUPPER:
    case UFLOWER:
        utf8_recase(tag == UFUPPER? UTF8_UPPER: UTF8_LOWER,
             db_val(arg1), -1, &csinfo);
        dbp_setn(res, csinfo.str, csinfo.utf8c);
        Xfree(csinfo.str);
        goto set_exit;
    case UFESCAPE: {            /* Only need to escape ASCII chars */
        const char *ip = db_val(arg1);  /* This is SHELL escaping... */
        dbp_set(res, "");        /* Start empty */
        while (*ip) {           /* Escape it? */
            if (strchr(" \"$&'()*;<>?\\`{|", *ip)) dbp_addch(res, '\\');
            dbp_addch(res, *ip++);
        }
        goto set_exit;
    }
    case UFSINDEX:
        retval = ue_itoa(strindex(db_val(arg1), db_val(arg2)));
        goto exit;
    case UFRINDEX:
        retval = ue_itoa(rstrindex(db_val(arg1), db_val(arg2)));
        goto exit;

/* Miscellaneous functions */
    case UFIND: {   /* Evaluate the next arg via temporary execstr */
        dbp_dcl(oldestr) = execstr;
        db_bufdef(nexecstr);
        db_copy(nexecstr, &arg1);       /* Updateable copy */
        db_flagon(nexecstr, DB_UPS);    /* Updateable ptr */
        execstr = &nexecstr;
        macarg(res);
        execstr = oldestr;
        db_free(nexecstr);
        goto set_exit;
    }

    case UFTRUTH:
        retval = ltos(ue_atoi(db_val(arg1)) == 42);
        goto exit;
    case UFASCII: {     /* Returns base unicode char - but keep old name... */
        unicode_t uc_res;
        (void)utf8_to_unicode(db_val(arg1), 0, istrlen(db_val(arg1)),
             &uc_res);
        retval = ue_itoa(uc_res);
        goto exit;
    }
/* Allow for unicode as:
 *      decimal codepoint
 *      hex codepoint   (0x...)
 *      U+hex           [0x must be chars 1 and 2]
 */
    case UFCHR: {
        if ((db_charat(arg1, 0) == 'U') && (db_charat(arg1, 1) == '+')) {
            db_overwriten_at(arg1, "0x", 2, 0);
        }
        char temp[8];
        int nb = unicode_to_utf8(ue_atoi(db_val(arg1)), temp);
        terminate_str(temp+nb);
        dbp_set(res, temp);
        goto set_exit;
    }
    case UFGTKEY: {     /* Allow for unicode input. -> utf-8 */
        char temp[8];
        int nb = unicode_to_utf8(tgetc(), temp);
        dbp_setn(res, temp, nb);
        goto set_exit;
    }
    case UFRND: {
            seed = abs(seed * 1721 + 10007);
/* Guard against div-by-zero (modulus == 0 -> SIGFPE) and against
 * llabs(LLONG_MIN), which is undefined because +|LLONG_MIN| does not
 * fit in long long.
 */
            long modulus = ue_atol(db_val(arg1));
            if (modulus == 0 || modulus == LONG_MIN) {
                retval = errorm;
                goto exit;
            }
            retval = ue_itoa(seed % labs(modulus) + 1);
            goto exit;
    }
    case UFENV:
        tsp = getenv(db_val(arg1));
        retval = (tsp == NULL)? "" : tsp;
        goto exit;
    case UFBIND:
        retval = transbind(db_val(arg1));
        goto exit;
    case UFEXIST:   /* Need to "fixup" the arg */
        retval = ltos(fexist(fixup_fname(db_val(arg1))));
        goto exit;
    case UFBXIST:
        retval = ltos(bfind(db_val(arg1), 0, 0) != NULL);
        goto exit;
    case UFFIND:
        tsp = flook(db_val(arg1), TRUE, ONPATH);
        retval = (tsp == NULL)? "" : tsp;
        goto exit;
    case UFXLATE:
        retval = xlat(db_val(arg1), db_val(arg2), db_val(arg3));
        goto exit;
    case UFGRPTEXT:
        dbp_copy(res, group_match(ue_atoi(db_val(arg1))));
        goto set_exit;
    case UFPRINTF:
        dbp_uesprintf(res, &arg1);
        goto set_exit;
    case UFPTTEX:
        retval = ptt_expand(&arg1);
        goto exit;

/* Real arithmetic is to precision 12 in G-style strings.
 * Use &ptf to format the results as you wish.
 * The first 5 all take 2 real args and retval = 1 real result (as strings)
 * Overflow results in +/-INF
 * Undeflow results in 0.
 * Invalid bit patterns result in NAN - but you shouldn't be able
 * to get those. However, you can enter NAN as a number, or
 * multiply INF by 0.
 * Arithmetic with these string values should still work.
 *
 */
    case UFRADD:
    case UFRSUB:
    case UFRTIMES:
    case UFRDIV:
    case UFRPOW:
    case UFRLESS:
    case UFRGREAT: {
        static char rdv_result[20];
        double d1 = strtod(db_val(arg1), NULL);
        double d2 = strtod(db_val(arg2), NULL);
        double res;
        switch(tag) {
        case UFRADD:    res = d1 + d2; break;
        case UFRSUB:    res = d1 - d2; break;
        case UFRTIMES:  res = d1 * d2; break;
        case UFRDIV:    res = d1 / d2; break;
        case UFRPOW:    res = pow(d1, d2); break;
        case UFRLESS:   retval = ltos(d1 < d2); goto exit;
        default:        retval = ltos(d1 > d2); goto exit;  /* UFRGREAT */
        }
        snprintf(rdv_result, 20, "%.12G", res);
/* Solaris may use inf, Inf, INF, infinity, Infinity or INFINITY
 * and nan or NaN.
 * Standardize them.
  */
#if __sun
    int si = (rdv_result[0] == '-')? 1: 0;
    if ((rdv_result[si] == 'i') || (rdv_result[si] == 'I'))
        strcpy(rdv_result+si, "INF");
    else if ((rdv_result[si] == 'n') || (rdv_result[si] == 'N'))
        strcpy(rdv_result+si, "NAN");
#endif
        retval = rdv_result;
        goto exit;
    }
/* There IS NO UFREQUAL!!! You should never compare reals for equality! */
    case UFR2I: {       /* Add checks for overflow on conversion */
        errno = 0;
        feclearexcept(FE_ALL_EXCEPT);
        int1 = lround(strtod(db_val(arg1), NULL));
        if ((errno != 0) || (fetestexcept(FE_INVALID|FE_OVERFLOW) != 0)) {
            retval = "TOOBIG";
        }
        else {
            retval = ue_itoa(int1);
        }
        goto exit;
    }
    }
    exit(-11);          /* Should never get here */

exit:
    dbp_set(res, retval);
set_exit:
    db_free(arg1);
    db_free(arg2);
    db_free(arg3);
    return;
}

/* Look up a user var's value (%xxx)
 *
 * char *vname;                 name of user variable to fetch
 */
static void gtusr(dbp_dcl(res), const char *vname) {
    int vnum;       /* Ordinal number of user var */

/* Scan the list looking for the user var name */
    for (vnum = 0; vnum < MAXVARS; vnum++) {    /* Only MAXVARS can be used */
        if (uv[vnum].name[0] == 0) break;
/* If a user var is being used in the same statement as it is being set
 *      set %test &add %test 1
 * then we can up with the name existing, but no value set...
 * We must check for this to avoid a crash!
 */
        if ((strcmp(vname, uv[vnum].name) == 0)) {
            if (db_val(uv[vnum].value))  {
                dbp_copy(res, &(uv[vnum].value));
            }
            else {
                dbp_set(res, errorm);
            }
            return;
        }
    }

/* Return errorm if we run off the end */
    dbp_set(res, errorm);
    return;
}

/* Look up a buffer var's value (.xxx)
 *
 * char *vname;                 name of user variable to fetch
 */
static void gtbvr(dbp_dcl(res), const char *vname) {
    int vnum;       /* Ordinal number of user var */

    if (!execbp || !execbp->bv) {
        dbp_set(res, errorm);
        return;
    }

/* Scan the list looking for the user var name */
    struct simple_variable *tp = execbp->bv;
    for (vnum = 0; vnum < BVALLOC; vnum++, tp++) {  /* Only BVALLOC used */
        if ((strcmp(vname, tp->name) == 0)) {
            if (db_val(tp->value))  {
                dbp_copy(res, &(tp->value));
            }
            else {
                dbp_set(res, errorm);
            }
            return;
        }
    }

/* Return errorm if we run off the end */
    dbp_set(res, errorm);
    return;
}

/* gtenv()
 *
 * char *vname;                 name of environment variable to retrieve
 *
 * This returns things which already exist, some of which might contain
 * a NUL.
 */
static void gtenv(dbp_dcl(res), const char *vname) {
    unsigned int vnum;  /* Ordinal number of var referenced */

/* Scan the list, looking for the referenced name */
    for (vnum = 0; vnum < ARRAY_SIZE(evl); vnum++)
        if (strcmp(vname, evl[vnum].var) == 0) break;

/* Return errorm on a bad reference, unless there is an environment
 * variable of that name.
 */
    if (vnum == ARRAY_SIZE(evl)) {
        char *ename = getenv(vname);
        if (ename != NULL)  dbp_set(res, ename);
        else                dbp_set(res, errorm);
        return;
    }

    const char *tmpres;
#define setval(a) { tmpres = (a); break; }

/* Otherwise, fetch the appropriate value */
    switch (evl[vnum].tag) {
    case EVFILLCOL:         setval(ue_itoa(fillcol));
    case EVPAGELEN:         setval(ue_itoa(term.t_nrow));
    case EVCURCOL:          setval(ue_itoa(getccol() + 1));
    case EVCURLINE:         setval(ue_itoa(getcline()));
    case EVCURWIDTH:        setval(ue_itoa(term.t_ncol));
    case EVCBUFNAME:        setval(curbp->b_bname);
    case EVCFNAME:          setval(curbp->b_rpname);
    case EVDFNAME:          setval(curbp->b_dfname);
    case EVDEBUG:           setval(ue_itoa(macbug));
    case EVSTATUS:          setval(ltos(cmdstatus));
    case EVASAVE:           setval(ue_itoa(gasave));
    case EVACOUNT:          setval(ue_itoa(gacount));
    case EVLASTKEY:         setval(ue_itoa(inkey.last));
    case EVCURCHAR: {   /* Make this setval the current Unicode base char */
        unicode_t uc_res;
        if (lused(curwp->w.dotp) == curwp->w.doto) uc_res = '\n';
        else    /* Must be something on line, so ltext() is OK */
            (void)utf8_to_unicode(ltext(curwp->w.dotp), curwp->w.doto,
                 lused(curwp->w.dotp), &uc_res);
        setval(ue_itoa(uc_res));
    }
    case EVDISCMD:          setval(ltos(discmd));
    case EVVERSION:         setval(VERSION);
    case EVPROGNAME:        setval(PROGRAM_NAME_LONG);
    case EVSEED:            setval(ue_itoa(seed));
    case EVDISINP:          setval(ltos(disinp));
    case EVWLINE:           setval(ue_itoa(curwp->w_ntrows));
    case EVCWLINE:          setval(ue_itoa(getwpos()));
    case EVTARGET:          setval(ue_itoa(curgoal));
    case EVSEARCH:
        dbp_copy(res, &pat);
        return;
    case EVREPLACE:
        dbp_copy(res, &rpat);
        return;
    case EVMATCH:
        dbp_copy(res, group_match(0));
        return;
    case EVKILL:
        getkill(res);
        return;
    case EVCMODE:           setval(ue_itoa(curbp->b_mode));
    case EVGMODE:           setval(ue_itoa(gmode));
    case EVPENDING:         setval(ltos(TTtypahead()));
    case EVLWIDTH:          setval(ue_itoa(lused(curwp->w.dotp)));
    case EVLINE:
        dbp_setn(res, ltext(curwp->w.dotp), lused(curwp->w.dotp));
        return;
    case EVRVAL:            setval(ue_itoa(rval));
    case EVTAB:             setval(ue_itoa(tabmask + 1));
    case EVOVERLAP:         setval(ue_itoa(overlap));
    case EVSCROLLJUMP:      setval(ue_itoa(scrolljump));
    case EVSCROLL:          setval(ltos(1));    /* Always TRUE */
    case EVINMB:            setval(ue_itoa(inmb));
    case EVFCOL:            setval(ue_itoa(curwp->w.fcol) + 1);
    case EVHJUMP:           setval(ue_itoa(hjump));
    case EVHSCROLL:         setval(ltos(hscroll));
    case EVYANKMODE:        switch (yank_mode) {
                            case Old:   setval("old");
                            case GNU:   setval("gnu");
                            default:    setval("");
                            }
                            break;
    case EVAUTOCLEAN:       setval(ue_itoa(autoclean));
    case EVREGLTEXT:        setval(regionlist_text);
    case EVREGLNUM:         setval(regionlist_number);
    case EVAUTODOS:         setval(ltos(autodos));
    case EVSDTKSKIP:        setval(ue_itoa(showdir_tokskip));
    case EVUPROCOPTS:       setval(ue_itoa(uproc_opts));
    case EVFORCESTAT:       setval(force_status);
    case EVEQUIVTYPE:
/* Can't use switch - utf8proc_NFC etc. are not constants.
 * We'll put the standard setting first...
 */
            if (equiv_handler == utf8proc_NFKC) setval("NFKC");
            if (equiv_handler == utf8proc_NFC)  setval("NFC");
            if (equiv_handler == utf8proc_NFD)  setval("NFD");
            setval("NFKD");
            break;
    case EVSRCHCANHUNT:     setval(ue_itoa(srch_can_hunt));
    case EVULPCOUNT:        setval(ue_itoa(uproc_lpcount));
    case EVULPTOTAL:        setval(ue_itoa(uproc_lptotal));
    case EVULPFORCED:       setval(ue_itoa(uproc_lpforced));
    case EVSDOPTS:          setval(showdir_opts);
    case EVGGROPTS:         setval(ue_itoa(ggr_opts));
    case EVSYSTYPE:
    case EVPROCTYPE: {
        static struct utsname tuname;
        uname(&tuname);
        setval((evl[vnum].tag == EVSYSTYPE)? tuname.sysname: tuname.machine);
    }
    case EVFORCEMODEON:     setval(ue_itoa(force_mode_on));
    case EVFORCEMODEOFF:    setval(ue_itoa(force_mode_off));
    case EVPTTMODE:         if (curbp->b_mode & MDPHON)
                                tmpres = ptt->b_bname + 1;  /* Omit "/" */
                            else
                                tmpres = "";
                            break;
    case EVVISMAC:          setval(ltos(vismac));
    case EVFILOCK:          setval(ltos(filock));
    case EVCRYPT:           setval(ue_itoa(crypt_mode));
    case EVBRKTMS: {
/* We deal in ms, so need to convert from the s + ns of timespec */

        time_t wt = (pause_time.tv_sec * 1000000000) + pause_time.tv_nsec;
        wt = wt/1000000;    /* ns -> ms */
        setval(ue_itoa(wt));
    }
/* This is a series of strings, so return it in a format that would
 * reparse to the correct setting.
 */
    case EVPPFXMAP: {
        dbp_clear(res);
        for (int i = 0; i < path_pfx_map_valid; i++) {
            dbp_append(res, path_pfx_map_from[i]);
            dbp_append(res, "~0");
            dbp_append(res, path_pfx_map_to[i]);
            dbp_append(res, "~0");
        }
        return;
    }
    case EVTERM:            setval(termval);
    case EVOVFLW:           setval(ue_itoa(ovflw));
    case EVNDISPLAY:        setval(ue_itoa(nodisplay));
    default:    setval(errorm); /* Shouldn't happen */
    }
    dbp_set(res, tmpres);
    return;

}

/* find the type of a passed token
 *
 * char *token;         token to analyze
 */
int gettyp(const char *token) {
    char c;         /* first char in token */

    if (!token || ((c = *token) == '\0')) return TKNUL; /* No blanks!!! */

/* A numeric literal?
 * *GGR* allow for -ve ones too. -n and .nnn are numbers
 */
    char cn;
    if (c == '-' || c == '.')   cn = token[1];
    else                        cn = token[0];
    if (cn >= '0' && cn <= '9') return TKLIT;

    switch (c) {
    case '"':   return TKSTR;
    case '!':   return TKDIR;
    case '@':   return TKARG;
    case '#':   return TKBUF;
    case '$':   return TKENV;
    case '%':   return TKVAR;
    case '&':   return TKFUN;
    case '*':   return TKLBL;
    case '.':   return TKBVR;
    case ';':   return TKCMT;
    }
    return TKCMD;
}

/* find the value of a token
 *
 * char *token;         token to evaluate
 */
static db_bufdef(valres);       /* static temporary val */

/* Incoming token is a dyn_buf, so that strings may contain NULs */

int getval(dbp_dcl(token), dbp_dcl(res)) {
    struct buffer *bp;          /* temp buffer pointer */

    dbp_set(res, "");           /* So we know what we start with */

    if (dbp_len(token) == 0) return TRUE;

/* For most of these we want to look at the text from the second
 * character, so make a local copy of token in this state.
 * This "copy" uses the original buffer - so we make sure that it
 * can't be inadvertently changed.
 * But we CAN update asp/alen in our copy of the meta-data.
  */

    db_dcl(tok1);
    tok1 = *token;
    db_flagon(tok1, DB_UPS);    /* Make the val ptr updateable */
    db_upval(tok1, db_val(tok1)+1);
    db_flagoff(tok1, DB_UPS);   /* Make the val ptr non-updateable */
    db_flagon(tok1, DB_FXD);    /* Ensure nothing we do modifies token! */

    switch (gettyp(dbp_val(token))) {   /* First char won't be NUL */
    case TKNUL:
    case TKCMT:
        return FALSE;

    case TKARG: {               /* interactive argument */

/* We allow internal uemacs code to set the response of the next TKARG
 * (this was set-up so that the showdir user-proc could be given a
 * "pre-loaded" response).
 */
        int do_fixup = (uproc_opts & UPROC_FIXUP);
        uproc_opts = 0;         /* Always reset flags after use */
        if (userproc_arg) {
            db_set(valres, userproc_arg);
        }
        else if (0 == db_cmp(tok1, "@")) {  /* @:"@" returns "" */
            db_set(valres, "");
        }
        else {
/* GGR - There is the possibility (actually, certainty) of an illegal
 * overlap of args here. So it must be done to a temporary buffer.
 *              strcpy(token, getval(token+1));
 */
            int distmp = discmd;    /* Remember initial state */
            discmd = TRUE;
            int status = getstring(db_val(tok1), &valres, CMPLT_NONE);
            discmd = distmp;
            if (status == ABORT) goto have_error;
        }
        if (do_fixup) dbp_set(res, fixup_full(db_val(valres)));
        else dbp_copy(res, &valres);
        return TRUE;
    }
/* NOTE that using #buffer-name to get a buffer's content gets the
 * current line and advances the buffer (and, possibly, window) to the
 * next line.
 * So repeating the fetch gets the next line each time.
 */
    case TKBUF: {                /* buffer contents fetch */
/* Grab the right buffer */
        bp = bfind(db_val(tok1), FALSE, 0);
        if (bp == NULL) goto have_error;

/* If the buffer is displayed, use the window vars instead of the buffer vars
 * But it might not be the current window!
 * If not we'll take the first matching entry in the window list
 */
        struct window *awp = NULL;
        if (bp->b_nwnd > 0) {
            if (bp == curwp->w_bufp) {  /* It is the current window */
                awp = curwp;
            }
            else {
                struct window *wp;
                for (wp = wheadp; wp != NULL; wp = wp->w_wndp) {
                    if (bp == wp->w_bufp) {
                        awp = wp;       /* Found it */
                        break;
                    }
                }
            }
            if (awp) {
                bp->b.dotp = awp->w.dotp;
                bp->b.doto = awp->w.doto;
            }
        }

/* Make sure we are not at the end */
        if (bp->b_linep == bp->b.dotp) goto have_error;

/* Grab the line (which may be empty) as an argument - then */
        int blen = lused(bp->b.dotp) - bp->b.doto;
        dbp_setn(res, ltext(bp->b.dotp) + bp->b.doto, blen);

/* And step the buffer's line ptr ahead a line */
        bp->b.dotp = bp->b.dotp->l_fp;
        bp->b.doto = 0;

/* If we found a displayed buffer, reset the window ptr vars */
        if (awp) {
            awp->w.dotp = bp->b.dotp;
            awp->w.doto = 0;
            awp->w_flag |= WFMOVE;
        }

/* And return the spoils */
        return TRUE;
    }
    case TKVAR:
        gtusr(res, db_val(tok1));
        return TRUE;
    case TKBVR:
        gtbvr(res, db_val(tok1));
        return TRUE;
    case TKENV:
        gtenv(res, db_val(tok1));
        return TRUE;
    case TKFUN:
        gtfun(res, db_val(tok1));
        return TRUE;
    case TKDIR:
    case TKLBL:
        goto have_error;
    case TKLIT:
        dbp_copy(res, token);
        return TRUE;
    case TKSTR:
        dbp_copy(res, &tok1);
        return TRUE;
    case TKCMD:
        dbp_copy(res, token);
        return TRUE;
    }
have_error:
    dbp_set(res, errorm);
    return FALSE;
}

/* Find a variables type and name.
 *
 * @var: name of variable to get.
 * @vd: structure to hold type and pointer.
 * @create: only add new entry for user and buffer vars if this is set
 *   (use to be @size: size of variable array., but that was always NVSIZE+1)
 */
static void findvar(const char *var, struct variable_description *vd,
     int vcreate) {
    int vnum;       /* subscript in variable arrays */
    int vtype;      /* type to return */

    vnum = -1;
fvar:
    vtype = -1;
    switch (var[0]) {

    case '$': {         /* Check for legal enviromnent var */
        struct bc_res *tp = start_item(var+1, &evl_info);
        if (tp->test_res == 0) {
            vtype = TKENV;   /* Found it */
            vnum = tp->idx;
        }
        break;
    }
    case '%': {         /* Check for existing legal user variable */
        for (vnum = 0; vnum < MAXVARS; vnum++)  /* Only for MAXVARS */
            if (strcmp(var+1, uv[vnum].name) == 0) {
                vtype = TKVAR;
                break;
            }
        if (vnum < MAXVARS || !vcreate) break;
/* Reject names that won't fit in the fixed-size name field. */
        if (strlen(var+1) >= sizeof(uv[0].name)) break;
        for (vnum = 0; vnum < MAXVARS; vnum++)  /* Create a new one??? */
            if (uv[vnum].name[0] == 0) {
                vtype = TKVAR;
                strcpy(uv[vnum].name, var+1);
                user_var_sorted = FALSE;    /* Needs a sort for completion */
                break;
            }
        break;
    }
    case '.': {         /* A buffer variable - only for execbp! */
        if (!execbp) break;
/* Need to create a set...free()d in bclear().
 * We need an extra (empty) value at the end for the del-simple_var code.
 */
        if (!execbp->bv) {
            execbp->bv = Xmalloc((BVALLOC+1)*sizeof(struct simple_variable));
            struct simple_variable *tp = execbp->bv;
            int count = BVALLOC+1;
            while(count--) {
                terminate_str(tp->name);    /* Makes it empty */
                tp->value = new_db;
                tp++;
            }
        }
        else {              /* ...or check whether it is there */
            for (vnum = 0; vnum < BVALLOC; vnum++) {    /* Only BVALLOC used */
                if (!strcmp(var+1, execbp->bv[vnum].name)) {
                    vtype = TKBVR;
                    break;
                }
            }
            if (vnum < BVALLOC) break;
        }
        if (!vcreate) break;
/* Reject names that won't fit in the fixed-size name field. */
        if (strlen(var+1) >= sizeof(execbp->bv[0].name)) break;
        for (vnum = 0; vnum < BVALLOC; vnum++)  /* Create a new one??? */
            if (execbp->bv[vnum].name[0] == '\0') {
                vtype = TKBVR;
                strcpy(execbp->bv[vnum].name, var+1);
                break;
            }
        break;
    }
    case '&': {         /* A function to generate the name? */
        db_set(valres, var);
        db_bufdef(tbuf);
        getval(&valres, &tbuf);
        var = db_val(tbuf);
        db_free(tbuf);
        goto fvar;
    }
    }

/* Return the results */
    vd->v_num = vnum;
    vd->v_type = vtype;
    return;
}

/* Set a variable.
 *
 * @var: variable to set.
 * @value: value to set to.
 */
static int svar(struct variable_description *var, dbp_dcl(val)) {
    int vnum;       /* ordinal number of var referenced */
    int vtype;      /* type of variable to set */
    int status;     /* status return */

/* For simplicity of things not expecting NULs */
    const char *value = dbp_val(val);

/* simplify the vd structure (we are gonna look at it a lot) */
    vnum = var->v_num;
    vtype = var->v_type;

/* and set the appropriate value */
    status = TRUE;
    switch (vtype) {
    case TKVAR:             /* set a user variable */
        db_copy(uv[vnum].value, val);
        break;

    case TKBVR:             /* set a buffer variable - findvar check BTPROC */
        db_copy(execbp->bv[vnum].value, val);
        break;

    case TKENV:             /* set an environment variable */
        switch (vnum) {

/* All of these are read-only */
        case EVDFNAME:
        case EVVERSION:
        case EVPROGNAME:
        case EVSEARCH:
        case EVMATCH:
        case EVKILL:
        case EVPENDING:
        case EVLWIDTH:
        case EVRVAL:
        case EVINMB:
        case EVULPCOUNT:
        case EVULPTOTAL:
        case EVULPFORCED:
        case EVSYSTYPE:
        case EVFORCEMODEON:
        case EVFORCEMODEOFF:
        case EVTERM:
        case EVSCROLL:
        case EVPAGELEN:
        case EVCURWIDTH:
            status = FALSE;
            break;

        case EVFILLCOL:
            fillcol = ue_atoi(value);
            break;
        case EVCURCOL:
            srch_can_hunt = 0;
            status = setccol(ue_atoi(value) - 1);
            break;
        case EVCURLINE:
            srch_can_hunt = 0;
            status = gotoline(TRUE, ue_atoi(value));
            break;
        case EVCBUFNAME:
            if (set_buffer_name(value))
                upmode(curbp);
            else
                status = FALSE;
            break;
        case EVCFNAME:
            set_buffer_filenames(curbp, value);
            upmode(curbp);
            break;
        case EVDEBUG:
            macbug = ue_atoi(value);
            break;
        case EVSTATUS:
            cmdstatus = stol(value);
            break;
        case EVASAVE:
            gasave = ue_atoi(value);
            break;
        case EVACOUNT:
            gacount = ue_atoi(value);
            break;
        case EVLASTKEY:
            inkey.last = ue_atoi(value);
            break;
        case EVCURCHAR: {   /* 0 is a valid value to set here */
            unicode_t cc;
            if (!set_col_unicode(val, &cc, NULL, (int[]){0, INT_MIN})) {
                mlforce_one(1, "$curchar must be a single Unicode character");
                status = FALSE;
            }
            else {
                srch_can_hunt = 0;
                ldelgrapheme(1, FALSE); /* Delete 1 char-place */
                linsert_uc(1, cc);
                back_grapheme(1);
            }
            break;
        }
        case EVDISCMD:
            discmd = stol(value);
            break;
        case EVSEED:
            seed = ue_atoi(value);
            break;
        case EVDISINP:
            disinp = stol(value);
            break;
        case EVWLINE:
            status = resize(TRUE, ue_atoi(value));
            break;
        case EVCWLINE:
            srch_can_hunt = 0;
            status = forwline(TRUE, ue_atoi(value) - getwpos());
            break;
        case EVTARGET:
            curgoal = ue_atoi(value);
            com_flag |= CFCPCN; /* Set this flag */
            break;
        case EVREPLACE:
            db_set(rpat, value);
/* Let getstring() know, via the search code, so that it can update
 * the prompt if it needs to (it might not).
 * Set the current mb level, so that any level below will see it.
 */
            prmpt_buf.repl_lvl = mb_info.mbdepth;
            break;
        case EVCMODE:
            srch_can_hunt = 0;
            curbp->b_mode = ue_atoi(value);
            upmode(curbp);
            break;
        case EVGMODE:
            gmode = ue_atoi(value);
            break;
        case EVLINE:
            srch_can_hunt = 0;
/* Just replace the current line's text with this text, and put dot at 0 */
            struct line *tlp = curwp->w.dotp;
            db_set(tlp->l_, value);
            curwp->w.doto = 0;      /* Has to go somewhere */
            break;
        case EVTAB:
            tabmask = ue_atoi(value) - 1;
/* tab can only be set to 8 or 4 */
            if (tabmask != 0x07 && tabmask != 0x03) tabmask = 0x07;
            curwp->w_flag |= WFHARD;
            break;
        case EVOVERLAP:
            overlap = ue_atoi(value);
            break;
        case EVSCROLLJUMP:
            scrolljump = ue_atoi(value);
            break;
        case EVFCOL:
            curwp->w.fcol = ue_atoi(value) - 1;
            if (curwp->w.fcol < 0) curwp->w.fcol = 0;
            curwp->w_flag |= WFHARD | WFMODE;
            break;
        case EVHJUMP:
            hjump = ue_atoi(value);
            if (hjump < 1) hjump = 1;
            if (hjump > term.t_ncol - 1) hjump = term.t_ncol - 1;
            break;
        case EVHSCROLL:
            hscroll = stol(value);
            lbound = 0;
/* If we have switched it off, we need to undo any exisiting visible
 * hscroll.
 * Easiest done by temporarily switching to col0, updating then switching
 * back to where we were...
 */
            if (!hscroll) {
                int sdoto = curwp->w.doto;
                curwp->w.doto = 0;
                update(TRUE);
                curwp->w.doto = sdoto;
            }
            break;
        case EVYANKMODE:
            if (strcmp("old", value) == 0)
                yank_mode = Old;
            else if (strcmp("gnu", value) == 0)
                yank_mode = GNU;
            break;      /* For anything else, leave unset */
        case EVAUTOCLEAN:
           {int old_autoclean = autoclean;
            autoclean = ue_atoi(value);
            if (autoclean >= 0 && autoclean < old_autoclean) dumpdir_tidy();
           }
            break;
        case EVREGLTEXT:    /* These two are... */
        case EVREGLNUM:     /* ...very similar */
            if (strlen(value) >= MAX_REGL_LEN) {
                mlforce(0, "String too long - max %d", MAX_REGL_LEN - 1);
                status = FALSE;
                break;
            }
            strcpy((vnum == EVREGLTEXT)? regionlist_text: regionlist_number,
                  value);
            break;
        case EVAUTODOS:
            autodos = stol(value);
            break;
        case EVSDTKSKIP:
            showdir_tokskip = ue_atoi(value);
            break;
        case EVUPROCOPTS:
            uproc_opts = ue_atoi(value);
            break;
/* Set the Equiv handler. Default is utf8proc_NFKC.
 * Just in case this could usefully produce different results...
 */
        case EVEQUIVTYPE: {
            static char choices[] = "NFC NFD NFKD";
            char *which = strstr(choices, value);
            equiv_handler = utf8proc_NFKC;  /* Default */
            if (which) {
                switch(which - choices) {
                case 0:  equiv_handler = utf8proc_NFC;  break;
                case 4:  equiv_handler = utf8proc_NFD;  break;
                case 8:  equiv_handler = utf8proc_NFKD; break;
                }
            }
            break;
        }
        case EVSRCHCANHUNT:
            srch_can_hunt = ue_atoi(value);
            break;
/* There are only 5 (MAX_SD_OPTS) options, so any attempt to set more
 * is an error.
 */
        case EVSDOPTS:
            if (strlen(value) > MAX_SD_OPTS) status = FALSE;
            else strcpy(showdir_opts, value);
            break;
        case EVGGROPTS:
            ggr_opts = ue_atoi(value);
            break;
        case EVVISMAC:
            vismac = stol(value);
            break;
        case EVFILOCK:
            filock = stol(value);
            break;
        case EVCRYPT: {
            int new_mode = ue_atoi(value);
            int fail = 0;
/* There must no unexpected bits set and a valid value in the bottom bits. */

            do {
                if ((new_mode & ~(CRYPT_VALID))) {
                    fail = 1;
                    break;
                }
                int key_fill = (new_mode & CRYPT_MODEMASK);
                switch(key_fill) {  /* Check for a valid value */
                case CRYPT_RAW:
                case CRYPT_FILL63:
                    break;
                default:
                    fail = 1;
                }
            } while(0);     /* 1-pass block */
            if (fail) {
               mlforce(0, "0x%x is an invalid $crypt-mode setting", new_mode);
               status = FALSE;
            }
            else {
/* If we a have an encryption key set we have to handle this by
 * encrypting it under the old key (which is a decrypt, as it's symmetric)
 * and then encrypt it again under the new mode.
 * For all buffers that have a key.
 * NOTE that in order to set an encryption key you must have first set
 * crypt_mode, so if crypt_mode is still unset there is no encryption key.
 */
                if (crypt_mode != 0) {
                    int old_mode = crypt_mode;
                    for (struct buffer *bp = bheadp;
                         bp != NULL; bp = bp->b_bufp) {
                        if (bp->b_keylen > 0) {
                            crypt_mode = old_mode;
                            myencrypt(NULL, 0);
                            myencrypt(bp->b_key, bp->b_keylen);
                            crypt_mode = new_mode;
                            myencrypt(NULL, 0);
                            myencrypt(bp->b_key, bp->b_keylen);
                        }
                    }
                }
                crypt_mode = new_mode;
            }
            break;
        }
        case EVBRKTMS: {
/* We deal in ms, so need to convert to the s + ns of timespec */
            int bracket_ms = ue_atoi(value);
            if (bracket_ms >= 1000) {
                pause_time.tv_sec = bracket_ms/1000;
                bracket_ms -= (int)pause_time.tv_sec*1000;
            }
            else pause_time.tv_sec = 0;
            pause_time.tv_nsec = bracket_ms*1000000;
            break;
        }
        case EVPPFXMAP: {
/* The format of this variable is:
 *  found_prefix1~0replace_prefix1~0found_prefix2~0replace_prefix2...
 *  where ~0 is a NUL character.
 * We store the original string and work with a copy.
 */
            path_pfx_map = Xrealloc((char *)path_pfx_map,
                 (size_t)(dbp_len(val)+1));
            memcpy((char *)path_pfx_map, dbp_val(val), (size_t)dbp_len(val));
            int max_off = dbp_len(val);

            int offs = 0;
            int pi_ind = 0;
            const char *ntp = dbp_val(val);
            while(offs < max_off) {
                if (path_pfx_map_from[pi_ind])
                     Xfree((void *)path_pfx_map_from[pi_ind]);
                if (path_pfx_map_to[pi_ind])
                     Xfree((void *)path_pfx_map_to[pi_ind]);
                path_pfx_map_from[pi_ind] = strdup(ntp);
                path_pfx_map_from_len[pi_ind] = istrlen(ntp);
                offs += istrlen(ntp) + 1;
                if (offs < max_off) {   /* Check there is still some... */
                    ntp += strlen(ntp) + 1;
                    path_pfx_map_to[pi_ind] = strdup(ntp);
                    path_pfx_map_to_len[pi_ind] = istrlen(ntp);
                    offs += istrlen(ntp) + 1;
                    ntp += strlen(ntp) + 1;
                }
                pi_ind++;
                if (pi_ind >= MAX_PFX_MAP) break;
            }
            path_pfx_map_valid = pi_ind;
            udir_init();    /* Recalculate current, parent and home values */
            break;
        }
        case EVOVFLW:
            if (!set_col_unicode(val, &ovflw, (int[]){1, INT_MIN}, NULL)) {
                mlforce_one(1, "ovflw must be a 1 column width character");
                status = FALSE;
            }
            break;
        case EVNDISPLAY:
/* Anonymous arrays are OK for C99, and we compile with --std=gnu99 */
            if (!set_col_unicode(val, &nodisplay, (int[]){1, INT_MIN},
                 (int[]){-1, 0, INT_MIN})) {
                mlforce_one(1,
                     "nodisplay must be -1, 0 or a 1 column width character");
                status = FALSE;
            }
            break;
        }
        break;
    }
    return status;
}

/* Set a variable
 * The command front-end to svar
 * Also used by names.c
 *
 * int f;               default flag
 * int n;               numeric arg (can override prompted value)
 */
int setvar(int f, int n) {
    int status;                     /* status return */
    struct variable_description vd; /* variable num/type */

    db_bufdef(var);         /* name of variable to set */
    db_bufdef(varval);      /* value to set */

/* First get the variable to set.. */
    if (clexec == FALSE) {
        status = mlreply("Variable to set: ", &var, CMPLT_VAR);
        if (status != TRUE) return status;
    }
    else {      /* macro line argument - grab token and skip it */
        token(execstr, &var);
   }

/* Check the legality and find the var */
    findvar(db_val(var), &vd, TRUE);

/* If it's not legal....bitch */
    if (vd.v_type == -1) {
        mlwrite("No such variable as '%s'", db_val(var));
        status = FALSE;
        goto exit;
    }

/* Get the value for that variable */
    if (f == TRUE) db_set(varval, ue_itoa(n));
    else {
        status = mlreply("Value: ", &varval, CMPLT_NONE);
        if (status != TRUE) goto exit;
    }

/* And set the appropriate value */

    status = svar(&vd, &varval);

/* If $debug & 0x01, every assignment will be reported in the minibuffer.
 *      The user then needs to press a key to continue.
 *      If that key is abortc (ctl-G) the macro is aborted
 * If $debug & 0x02, every assignment will be reported in //Debug buffer
 *
 * NOTE that a user-macro can turn this off while running.
 *      This is used by the ones which set macbug and clear //Debug.
 */
    if (macbug && !macbug_off) {    /* More likely failure first */
        db_sprintf(glb_db, "(%s:%s:%s)", ltos(status),
             db_val(var), db_val(varval));

/* Write out the debug line to //Debug? */
        if (macbug & 0x2) {
            addline_to_anyb(&glb_db, bdbgp);
        }
/* Write out the debug line to the message line? */
        if (macbug & 0x1) {
            mlforce_one(0, db_val(glb_db));
            update(TRUE);

/* And get the keystroke */
            if (get1key() == abortc) {
                mlforce_one(0, MLbkt("Macro aborted"));
                status = FALSE;
            }
        }
    }

/* And return it */
exit:
    db_free(var);
    db_free(varval);
    return status;
}

/* Delete a user (%xxx) or buffer (.xxx) var.
 * These have the same structure - so we just need to know the pointer
 * of the one to delete. we just need to know how many is in the list sent
 *
 * delvar has already successfully run findvar for us
 */
static void del_simple_var(int idx, struct simple_variable *op, int listlen) {

/* We know where it is, so just move the rest of the array down 1.
 * Since there are never gaps, we can stop as soon as we get to an
 * empty variable name.
 */
    struct simple_variable *np = op+1;
    db_free(op->value);
    int vnum;
    for (vnum = idx; vnum < listlen; vnum++, op++, np++) {
        strcpy(op->name, np->name);
        op->value = np->value;
        if (op->name[0] == '\0') break;     /* All done */
    }
    terminate_str(np->name);                /* Makes it empty */
    np->value = new_db;
}

/* Delete a variable
 * Can only delete user and buffer variables.
 *
 * int f;               default flag
 * int n;               numeric arg (can override prompted value)
 */
int delvar(int f, int n) {
    UNUSED(f); UNUSED(n);
    int status;                     /* status return */
    struct variable_description vd; /* variable num/type */

    db_bufdef(var);         /* Variable to delete */

/* First get the variable to delete.. */
    if (clexec == FALSE) {
        status = mlreply("Variable to delete: ", &var, CMPLT_VAR);
        if (status != TRUE) return status;
    }
    else {      /* macro line argument - grab token and skip it */
        token(execstr, &var);
   }

/* Check the legality and find the var */
    findvar(db_val(var), &vd, FALSE);

/* Delete by type, or complain about the type */
    switch(vd.v_type) {
    case TKVAR:
        del_simple_var(vd.v_num, uv+(vd.v_num), MAXVARS);
        status = TRUE;
        goto exit;
    case TKBVR:
        del_simple_var(vd.v_num, &(execbp->bv[vd.v_num]), BVALLOC);
        status = TRUE;
        goto exit;
    case -1:
        mlwrite("No such variable as '%s'", db_val(var));
        break;
    default:
        mlwrite("Cannot delete '%s' (not a user or buffer variable)",
             db_val(var));
        break;
    }
    status = FALSE;
exit:
    db_free(var);
    return status;
}

#ifdef DO_FREE
/* Add a call to allow free() of normally-unfreed items here for, e.g,
 * valgrind usage.
 */
void free_eval(void) {
/* Just the variable indexes.
 * Buffer vars are freed in free_buffer.
 */
    Xfree(evl_info.ip);
    Xfree(ufc_info.ip);
    Xfree(next_envvar_index);
    for (int i = 0; i < MAXVARS; i++) { /* MAXVARS+1 never allocates */
        if (uv[i].name[0] == '\0') break;   /* End of list */
        db_free(uv[i].value);
    }
    db_free(xlres);
    db_free(pttres);
    db_free(valres);
    db_free(tfmt);
    db_free(tres);
    db_free(atoken);
    return;
}
#endif
