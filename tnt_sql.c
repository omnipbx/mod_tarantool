/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 2.0 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * Software distributed under the License is distributed on an "AS IS" basis,
 * WITHOUT WARRANTY OF ANY KIND, either expressed or implied. See the License
 * for the specific language governing rights and limitations under the
 * License.
 *
 * The Original Code is FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 *
 * The Initial Developer of the Original Code is
 * Anthony Minessale II <anthm@freeswitch.org>
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * tnt_sql.c -- statement splitter and classifier
 */

#include "tnt_sql.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int is_ident_start(char c)
{
	return isalpha((unsigned char)c) || c == '_';
}

static int is_ident_char(char c)
{
	return isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.';
}

/* Skip whitespace and comments; returns new position. */
static size_t skip_ws(const char *s, size_t len, size_t pos)
{
	while (pos < len) {
		if (isspace((unsigned char)s[pos])) {
			pos++;
		} else if (s[pos] == '-' && pos + 1 < len && s[pos + 1] == '-') {
			while (pos < len && s[pos] != '\n')
				pos++;
		} else if (s[pos] == '/' && pos + 1 < len && s[pos + 1] == '*') {
			pos += 2;
			while (pos + 1 < len && !(s[pos] == '*' && s[pos + 1] == '/'))
				pos++;
			pos = (pos + 2 < len) ? pos + 2 : len;
		} else {
			break;
		}
	}
	return pos;
}

SWITCH_DECLARE(size_t) tnt_sql_find_keyword(const char *s, size_t len, const char *kw)
{
	size_t kwlen = strlen(kw);
	size_t i;

	for (i = 0; i + kwlen <= len; i++) {
		size_t j;

		/* require a word boundary on the left (position 0 is a boundary) */
		if (i > 0 && is_ident_char(s[i - 1]))
			continue;
		for (j = 0; j < kwlen; j++) {
			if (tolower((unsigned char)s[i + j]) != tolower((unsigned char)kw[j]))
				break;
		}
		if (j == kwlen &&
			(i + kwlen == len || !is_ident_char(s[i + kwlen]))) {
			return i;
		}
	}
	return SIZE_MAX;
}

/* Copy an identifier starting at *pos into out; advances pos past it. */
static void parse_ident(const char *s, size_t len, size_t *pos, char *out, size_t outsz)
{
	size_t p = *pos;
	size_t n = 0;

	while (p < len && isspace((unsigned char)s[p]))
		p++;

	if (p < len && s[p] == '"') {
		/* quoted identifier */
		p++;
		while (p < len && s[p] != '"' && n + 1 < outsz) {
			out[n++] = s[p++];
		}
		if (p < len && s[p] == '"')
			p++;
	} else {
		while (p < len && is_ident_char(s[p]) && n + 1 < outsz) {
			out[n++] = (char)tolower((unsigned char)s[p++]);
		}
	}
	out[n] = '\0';
	*pos = p;
}

/* Skip an optional leading clause in CREATE/DROP TABLE and CREATE INDEX:
	*   IF [NOT] EXISTS
	* Returns the position after the clause, or the original position if absent.
	* tmp is a caller-owned scratch buffer of size tmpsz. */
static size_t skip_if_clause(const char *sql, size_t len, size_t pos,
							 char *tmp, size_t tmpsz)
{
	size_t p = skip_ws(sql, len, pos);
	size_t l = 0;

	while (p + l < len && is_ident_char(sql[p + l]) && l < tmpsz - 1) {
		tmp[l] = (char)tolower((unsigned char)sql[p + l]);
		l++;
	}
	tmp[l] = '\0';
	if (strcmp(tmp, "if"))
		return pos;			/* not an IF clause at all */

	p = skip_ws(sql, len, p + l);

	/* optional NOT (CREATE ... IF NOT EXISTS) */
	l = 0;
	while (p + l < len && is_ident_char(sql[p + l]) && l < tmpsz - 1) {
		tmp[l] = (char)tolower((unsigned char)sql[p + l]);
		l++;
	}
	tmp[l] = '\0';
	if (!strcmp(tmp, "not"))
		p = skip_ws(sql, len, p + l);

	/* then EXISTS */
	l = 0;
	while (p + l < len && is_ident_char(sql[p + l]) && l < tmpsz - 1) {
		tmp[l] = (char)tolower((unsigned char)sql[p + l]);
		l++;
	}
	tmp[l] = '\0';
	if (strcmp(tmp, "exists"))
		return pos;			/* "IF <other>": not a create/drop guard clause */

	return skip_ws(sql, len, p + l);
}

SWITCH_DECLARE(void) tnt_sql_classify(const char *sql, size_t start, size_t end, tnt_stmt_t *out)
{
	size_t p = skip_ws(sql, end, start);
	size_t word_len = 0;
	char word[16] = "";
	char w2[16] = "";
	char tmp[64] = "";

	memset(out, 0, sizeof(*out));
	out->sql = sql;
	out->start = start;
	out->end = end;

	while (p + word_len < end && is_ident_start(sql[p + word_len]))
		word_len++;

	if (!word_len)
		return;
	if (word_len >= sizeof(word))
		word_len = sizeof(word) - 1;
	for (size_t i = 0; i < word_len; i++)
		word[i] = (char)tolower((unsigned char)sql[p + i]);
	word[word_len] = '\0';

	if (!strcmp(word, "create")) {
		size_t q = skip_ws(sql, end, p + word_len);
		size_t l2 = 0;

		while (q + l2 < end && is_ident_start(sql[q + l2]))
			l2++;
		if (l2 >= sizeof(w2))
			l2 = sizeof(w2) - 1;
		for (size_t i = 0; i < l2; i++)
			w2[i] = (char)tolower((unsigned char)sql[q + i]);
		w2[l2] = '\0';

		if (!strcmp(w2, "table")) {
			size_t r = q + l2;
			out->type = TNT_STMT_CREATE_TABLE;
			r = skip_if_clause(sql, end, r, tmp, sizeof(tmp));
			parse_ident(sql, end, &r, out->table, sizeof(out->table));
		} else if (!strcmp(w2, "view")) {
			size_t r = q + l2;
			out->type = TNT_STMT_CREATE_VIEW;
			parse_ident(sql, end, &r, out->table, sizeof(out->table));
		} else if (!strcmp(w2, "index") || !strcmp(w2, "unique")) {
			/* CREATE [UNIQUE] INDEX [IF NOT EXISTS] <name> ON <table> */
			size_t r = q + l2;

			out->type = TNT_STMT_CREATE_INDEX;
			r = skip_ws(sql, end, r);
			if (!strcmp(w2, "unique")) {
				/* skip the "index" keyword */
				size_t l3 = 0;
				while (r + l3 < end && is_ident_start(sql[r + l3]))
					l3++;
				r = skip_ws(sql, end, r + l3);
			}
			/* optional IF NOT EXISTS */
			r = skip_if_clause(sql, end, r, tmp, sizeof(tmp));
			/* index name */
			parse_ident(sql, end, &r, tmp, sizeof(tmp));
			/* ON <table> */
			{
				size_t on = tnt_sql_find_keyword(sql + r, end - r, "on");
				if (on != SIZE_MAX) {
					size_t rr = skip_ws(sql, end, r + on + 2);
					parse_ident(sql, end, &rr, out->table, sizeof(out->table));
				}
			}
		}
	} else if (!strcmp(word, "alter")) {
		size_t q = skip_ws(sql, end, p + word_len);
		size_t l2 = 0;
		while (q + l2 < end && is_ident_start(sql[q + l2]))
			l2++;
		if (l2 >= sizeof(w2))
			l2 = sizeof(w2) - 1;
		for (size_t i = 0; i < l2; i++)
			w2[i] = (char)tolower((unsigned char)sql[q + i]);
		w2[l2] = '\0';
		if (!strcmp(w2, "table")) {
			size_t r = q + l2;
			out->type = TNT_STMT_ALTER_TABLE;
			parse_ident(sql, end, &r, out->table, sizeof(out->table));
		}
	} else if (!strcmp(word, "drop")) {
		size_t q = skip_ws(sql, end, p + word_len);
		size_t l2 = 0;
		while (q + l2 < end && is_ident_start(sql[q + l2]))
			l2++;
		if (l2 >= sizeof(w2))
			l2 = sizeof(w2) - 1;
		for (size_t i = 0; i < l2; i++)
			w2[i] = (char)tolower((unsigned char)sql[q + i]);
		w2[l2] = '\0';
		if (!strcmp(w2, "table")) {
			size_t r = q + l2;
			out->type = TNT_STMT_DROP_TABLE;
			r = skip_if_clause(sql, end, r, tmp, sizeof(tmp));
			parse_ident(sql, end, &r, out->table, sizeof(out->table));
		}
	} else if (!strcmp(word, "insert")) {
		size_t q = skip_ws(sql, end, p + word_len);
		size_t l2 = 0;
		while (q + l2 < end && is_ident_start(sql[q + l2]))
			l2++;
		if (l2 >= sizeof(w2))
			l2 = sizeof(w2) - 1;
		for (size_t i = 0; i < l2; i++)
			w2[i] = (char)tolower((unsigned char)sql[q + i]);
		w2[l2] = '\0';
		if (!strcmp(w2, "into")) {
			size_t r = q + l2;
			out->type = TNT_STMT_INSERT;
			parse_ident(sql, end, &r, out->table, sizeof(out->table));
		}
	} else if (!strcmp(word, "update")) {
		size_t q = skip_ws(sql, end, p + word_len);
		out->type = TNT_STMT_UPDATE;
		parse_ident(sql, end, &q, out->table, sizeof(out->table));
	} else if (!strcmp(word, "delete")) {
		size_t q = skip_ws(sql, end, p + word_len);
		size_t l2 = 0;
		while (q + l2 < end && is_ident_start(sql[q + l2]))
			l2++;
		if (l2 >= sizeof(w2))
			l2 = sizeof(w2) - 1;
		for (size_t i = 0; i < l2; i++)
			w2[i] = (char)tolower((unsigned char)sql[q + i]);
		w2[l2] = '\0';
		if (!strcmp(w2, "from")) {
			size_t r = q + l2;
			out->type = TNT_STMT_DELETE;
			parse_ident(sql, end, &r, out->table, sizeof(out->table));
		}
	} else if (!strcmp(word, "select")) {
		out->type = TNT_STMT_SELECT;
	} else if (!strcmp(word, "begin")) {
		out->type = TNT_STMT_BEGIN;
	} else if (!strcmp(word, "commit")) {
		out->type = TNT_STMT_COMMIT;
	} else if (!strcmp(word, "rollback")) {
		out->type = TNT_STMT_ROLLBACK;
	} else if (!strcmp(word, "pragma")) {
		out->type = TNT_STMT_PRAGMA;
	} else {
		out->type = TNT_STMT_UNKNOWN;
	}
}

SWITCH_DECLARE(int) tnt_sql_split(const char *sql, tnt_stmt_t *stmts, int cap)
{
	size_t len = strlen(sql);
	size_t i = 0;
	int n = 0;

	while (i < len && n < cap) {
		enum { ST_NORMAL, ST_SINGLE, ST_DOUBLE, ST_LINE, ST_BLOCK } st = ST_NORMAL;
		size_t stmt_start = skip_ws(sql, len, i);
		size_t p = stmt_start;
		int depth = 0;
		size_t stmt_end = stmt_start;

		if (stmt_start >= len)
			break;

		while (p < len) {
			char c = sql[p];

			switch (st) {
			case ST_NORMAL:
				if (c == '\'') {
					st = ST_SINGLE;
				} else if (c == '"') {
					st = ST_DOUBLE;
				} else if (c == '-' && p + 1 < len && sql[p + 1] == '-') {
					st = ST_LINE;
					p++;
				} else if (c == '/' && p + 1 < len && sql[p + 1] == '*') {
					st = ST_BLOCK;
					p++;
				} else if (c == '(') {
					depth++;
				} else if (c == ')') {
					if (depth > 0)
						depth--;
				} else if (c == ';' && depth == 0) {
					/* statement boundary: leave the scan loop */
					goto stmt_done;
				}
				break;
			case ST_SINGLE:
				if (c == '\'') {
					if (p + 1 < len && sql[p + 1] == '\'') {
						p++;		/* escaped '' stays inside the literal */
					} else {
						st = ST_NORMAL;
					}
				}
				break;
			case ST_DOUBLE:
				if (c == '"') {
					if (p + 1 < len && sql[p + 1] == '"') {
						p++;
					} else {
						st = ST_NORMAL;
					}
				}
				break;
			case ST_LINE:
				if (c == '\n')
					st = ST_NORMAL;
				break;
			case ST_BLOCK:
				if (c == '*' && p + 1 < len && sql[p + 1] == '/') {
					st = ST_NORMAL;
					p++;
				}
				break;
			}
			p++;
		}
stmt_done:
		/* trim trailing whitespace from the statement */
		stmt_end = p;
		while (stmt_end > stmt_start && isspace((unsigned char)sql[stmt_end - 1]))
			stmt_end--;

		if (stmt_end > stmt_start) {
			tnt_sql_classify(sql, stmt_start, stmt_end, &stmts[n]);
			n++;
		}

		/* advance past the ';' if present */
		if (p < len && sql[p] == ';')
			p++;
		i = p;
	}

	/* cap reached with input left: statements past TNT_SQL_MAX_STMTS are
		* dropped. Warn instead of silently truncating a core batch. */
	if (n >= cap && i < len) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_tarantool: batch has more than %d statements; "
						  "the rest (%zu bytes) is dropped\n",
						  cap, len - i);
	}

	return n;
}

static int tnt_sql_is_keyword(const char *s, size_t len);

/* 1 if w[0..len) matches one of the built-in Tarantool-reserved words or an
 * entry of the configurable extra list (words/nwords), case-insensitively.
 * The built-in defaults ("uuid", "alias") are always active; the <reserved>
 * section of tarantool.conf.xml can add more words without a rebuild. */
static int tnt_sql_reserved_match(const char *w, size_t len,
								  const char *const *words, int nwords)
{
	static const char *const base[] = { "uuid", "alias" };
	size_t k;

	for (k = 0; k < sizeof(base) / sizeof(base[0]); k++) {
		size_t bl = strlen(base[k]);

		if (len == bl && !strncasecmp(w, base[k], bl))
			return 1;
	}
	for (k = 0; k < (size_t)nwords; k++) {
		const char *wd = words ? words[k] : NULL;
		size_t wl = wd ? strlen(wd) : 0;

		if (wl == len && !strncasecmp(w, wd, len))
			return 1;
	}
	return 0;
}

/* Tarantool SQL reserves some words; when the core uses them as bare
 * identifiers (e.g. column name 'uuid'), the statement must quote them:
 * uuid -> "uuid", alias -> "alias". Double-quoting an identifier is always
 * safe, whether the word is reserved or not. words/nwords extends the
 * built-in list at runtime (tarantool.conf.xml <reserved> section). */
SWITCH_DECLARE(size_t) tnt_sql_quote_reserved(const char *src, char *dst, size_t dstcap,
											  const char *const *words, int nwords)
{
	size_t i = 0, o = 0;
	int prev_word = 0;		/* previous significant token was identifier-shaped */
	int prev_kw = 0;		/* ... and it was a SQL keyword */
	char prev_name[16];		/* text of the previous identifier-shaped token */
	size_t prev_nlen = 0;

	while (src[i] && o + 1 < dstcap) {
		char c = src[i];

		if (c == '\'' || c == '"') {
			/* copy a quoted section verbatim (string literal or an already
			 * quoted identifier) */
			char q = c;

			dst[o++] = src[i++];
			while (src[i] && o + 1 < dstcap) {
				dst[o++] = src[i];
				if (src[i] == q) {
					if (src[i + 1] == q) {	/* doubled quote escape */
						if (o + 1 >= dstcap)
							break;
						dst[o++] = src[i + 1];
						i += 2;
						continue;
					}
					i++;
					break;
				}
				i++;
			}
			prev_word = 0;
			prev_kw = 0;
			prev_nlen = 0;
			continue;
		}

		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_') {
			size_t start = i;
			size_t len;
			int quoted = 0;

			while ((src[i] >= 'A' && src[i] <= 'Z') || (src[i] >= 'a' && src[i] <= 'z') ||
				   (src[i] >= '0' && src[i] <= '9') || src[i] == '_')
				i++;
			len = i - start;
			if (tnt_sql_reserved_match(src + start, len, words, nwords)) {
				if (src[i] == '(') {
					/* 'uuid(' is a function call, not an identifier */
					quoted = 0;
				} else if (prev_kw && len == 3 && !strncasecmp(src + start, "key", 3) &&
						   prev_nlen == 7 &&
						   (!strncasecmp(prev_name, "primary", 7) ||
							!strncasecmp(prev_name, "foreign", 7))) {
					/* 'PRIMARY KEY' / 'FOREIGN KEY' is SQL syntax, not an
					 * identifier position — leave the word alone even when
					 * 'key' was added to the reserved dictionary */
					quoted = 0;
				} else if (!prev_word || prev_kw) {
					/* identifier position: after '( , .', at statement
					 * start, or after a SQL keyword (select/where/...) */
					quoted = 1;
				} else {
					/* preceded by another identifier: this is the TYPE
					 * position of a column definition (e.g.
					 * 'aliases_uuid UUID NOT NULL') — leave alone */
					quoted = 0;
				}
			}
			if (quoted) {
				if (o + len + 3 > dstcap)	/* quotes + NUL */
					goto done;
				dst[o++] = '"';
				memcpy(dst + o, src + start, len);
				o += len;
				dst[o++] = '"';
			} else {
				if (o + len >= dstcap)
					goto done;
				memcpy(dst + o, src + start, len);
				o += len;
			}
			prev_word = 1;
			prev_kw = tnt_sql_is_keyword(src + start, len);
			if (len < sizeof(prev_name)) {
				memcpy(prev_name, src + start, len);
				prev_nlen = len;
			} else {
				prev_nlen = 0;
			}
			continue;
		}

		if (c == '(' || c == ',' || c == '.') {
			/* identifier-list opener: the next word is a fresh identifier */
			prev_word = 0;
			prev_kw = 0;
			prev_nlen = 0;
		}
		dst[o++] = c;
		i++;
	}
done:
	dst[o] = '\0';
	if (src[i] != '\0') {
		/* the buffer was exhausted before the end of src: never let the
		 * caller send a silently TRUNCATED statement to Tarantool */
		return SIZE_MAX;
	}
	return o;
}

/* ------------------------------------------------------------------ */
/* statement templateize (translate-cache key layer)                   */
/* ------------------------------------------------------------------ */

static int tpl_put(char *tpl, size_t cap, size_t *n, char c)
{
	if (*n + 1 >= cap)
		return -1;
	tpl[(*n)++] = c;
	return 0;
}

static int tpl_val_store(tnt_sql_val_t *vals, int maxvals, int *nvals,
						 const char *payload, size_t plen, int is_string)
{
	tnt_sql_val_t *v;

	if (*nvals >= maxvals)
		return -1;			/* too many literals -> uncacheable */
	if (plen >= TNT_SQL_VAL_MAX)
		return -1;			/* payload too long -> uncacheable */
	v = &vals[(*nvals)++];
	memcpy(v->text, payload, plen);
	v->text[plen] = '\0';
	v->is_string = is_string;
	return 0;
}

SWITCH_DECLARE(int) tnt_sql_templateize(const char *sql, size_t start, size_t end,
										char *tpl, size_t tplcap,
										tnt_sql_val_t *vals, int maxvals, int *nvals)
{
	size_t p = start, n = 0;
	int prev_ident = 0;		/* last copied char was part of a name */
	enum { T_NORM, T_SQ, T_DQ, T_LC, T_BC } st = T_NORM;

	*nvals = 0;

	while (p < end) {
		char c = sql[p];

		switch (st) {
		case T_NORM:
			if (c == '\'') {
				/* single-quoted data literal: collect the unescaped payload */
				{
					char payload[TNT_SQL_VAL_MAX];
					size_t pl = 0;

					p++;
					while (p < end) {
						if (sql[p] == '\'') {
							if (p + 1 < end && sql[p + 1] == '\'') {
								if (pl + 1 < sizeof(payload))
									payload[pl++] = '\'';
								p += 2;
								continue;
							}
							break;	/* closing quote */
						}
						if (pl + 1 < sizeof(payload))
							payload[pl++] = sql[p];
						p++;
					}
					if (p >= end)
						return -1;	/* unterminated literal */
					if (tpl_val_store(vals, maxvals, nvals, payload, pl, 1))
						return -1;
					if (tpl_put(tpl, tplcap, &n, TNT_SQL_TPL_MARK))
						return -1;
					prev_ident = 0;
					p++;
					continue;
				}
			} else if (c == '"') {
				/* quoted identifier: copy verbatim, including the quotes */
				st = T_DQ;
				if (tpl_put(tpl, tplcap, &n, c))
					return -1;
			} else if (c == '-' && p + 1 < end && sql[p + 1] == '-') {
				st = T_LC;
				p++;
			} else if (c == '/' && p + 1 < end && sql[p + 1] == '*') {
				st = T_BC;
				p++;
			} else if ((c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
						c == '\f' || c == '\v')) {
				/* collapse whitespace runs to a single space */
				if (n && tpl[n - 1] != ' ') {
					if (tpl_put(tpl, tplcap, &n, ' '))
						return -1;
				}
			} else if (c == '\001') {
				return -1;	/* marker byte in the source -> uncacheable */
			} else if (c >= '0' && c <= '9' && !prev_ident) {
				/* bare number start -> data literal */
				{
					char payload[TNT_SQL_VAL_MAX];
					size_t pl = 0;

					while (p < end && ((sql[p] >= '0' && sql[p] <= '9') ||
									   sql[p] == '.' || sql[p] == 'x' ||
									   sql[p] == 'X' ||
									   (sql[p] >= 'a' && sql[p] <= 'f') ||
									   (sql[p] >= 'A' && sql[p] <= 'F'))) {
						if (pl + 1 < sizeof(payload))
							payload[pl++] = sql[p];
						p++;
					}
					if (tpl_val_store(vals, maxvals, nvals, payload, pl, 0))
						return -1;
					if (tpl_put(tpl, tplcap, &n, TNT_SQL_TPL_MARK))
						return -1;
					prev_ident = 0;
					continue;
				}
			} else {
				char lc = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;

				if (tpl_put(tpl, tplcap, &n, lc))
					return -1;
				prev_ident = is_ident_char(c);
			}
			break;
		case T_DQ:
			/* quoted identifier: verbatim (part of the schema shape) */
			if (tpl_put(tpl, tplcap, &n, c))
				return -1;
			if (c == '"') {
				if (p + 1 < end && sql[p + 1] == '"') {
					p++;
					if (tpl_put(tpl, tplcap, &n, '"'))
						return -1;
				} else {
					st = T_NORM;
				}
			}
			break;
		case T_SQ:
			/* unreachable: handled inline at the opening quote */
			st = T_NORM;
			break;
		case T_LC:
			if (c == '\n')
				st = T_NORM;
			break;
		case T_BC:
			if (c == '*' && p + 1 < end && sql[p + 1] == '/') {
				p++;
				st = T_NORM;
			}
			break;
		}
		p++;
	}

	tpl[n] = '\0';
	return 0;
}

SWITCH_DECLARE(int) tnt_sql_rebuild(const char *tpl, const tnt_sql_val_t *vals,
									int nvals, char *out, size_t cap)
{
	size_t p = 0, n = 0, len = strlen(tpl);
	int vi = 0;

	while (p < len) {
		char c = tpl[p];

		if (c == TNT_SQL_TPL_MARK) {
			const tnt_sql_val_t *v;

			if (vi >= nvals)
				return -1;	/* template/vals mismatch */
			v = &vals[vi++];
			if (v->is_string) {
				size_t k;

				if (n + 1 >= cap)
					return -1;
				out[n++] = '\'';
				for (k = 0; v->text[k]; k++) {
					if (v->text[k] == '\'') {
						if (n + 2 >= cap)
							return -1;
						out[n++] = '\'';
						out[n++] = '\'';
					} else {
						if (n + 1 >= cap)
							return -1;
						out[n++] = v->text[k];
					}
				}
				if (n + 1 >= cap)
					return -1;
				out[n++] = '\'';
			} else {
				size_t k;

				for (k = 0; v->text[k]; k++) {
					if (n + 1 >= cap)
						return -1;
					out[n++] = v->text[k];
				}
			}
			p++;
			continue;
		}
		if (n + 1 >= cap)
			return -1;
		out[n++] = c;
		p++;
	}
	out[n] = '\0';
	return vi == nvals ? 0 : -1;	/* every value must be consumed */
}

static int tnt_sql_is_keyword(const char *s, size_t len)
{
	static const char *const keywords[] = {
		"add", "alter", "and", "as", "by", "case", "column", "constraint",
		"create", "default", "delete", "desc", "distinct", "drop", "else",
		"end", "exists", "foreign", "from", "group", "having", "in", "index",
		"inner", "insert", "into", "is", "join", "key", "left", "like",
		"limit", "not", "null", "on", "or", "order", "outer", "primary",
		"references", "right", "select", "set", "table", "then", "unique",
		"update", "values", "view", "when", "where", NULL
	};
	int k;

	for (k = 0; keywords[k]; k++) {
		if (len == strlen(keywords[k]) && !strncasecmp(s, keywords[k], len))
			return 1;
	}
	return 0;
}

/* Lexical check of one statement span: unterminated string literals /
	* comments and unbalanced parentheses. Returns 0 when the span is sound;
	* reason (rcap bytes) carries the first problem found. */
static int sql_span_ok(const char *sql, size_t start, size_t end,
					   char *reason, size_t rcap)
{
	enum { ST_NORMAL, ST_SINGLE, ST_DOUBLE, ST_LINE, ST_BLOCK } st = ST_NORMAL;
	size_t p = start;
	int depth = 0;

	while (p < end) {
		char c = sql[p];

		switch (st) {
		case ST_NORMAL:
			if (c == '\'') {
				st = ST_SINGLE;
			} else if (c == '"') {
				st = ST_DOUBLE;
			} else if (c == '-' && p + 1 < end && sql[p + 1] == '-') {
				st = ST_LINE;
				p++;
			} else if (c == '/' && p + 1 < end && sql[p + 1] == '*') {
				st = ST_BLOCK;
				p++;
			} else if (c == '(') {
				depth++;
			} else if (c == ')') {
				if (depth > 0)
					depth--;
				else {
					snprintf(reason, rcap, "unmatched ')'");
					return -1;
				}
			}
			break;
		case ST_SINGLE:
			if (c == '\'') {
				if (p + 1 < end && sql[p + 1] == '\'')
					p++;		/* escaped '' stays inside the literal */
				else
					st = ST_NORMAL;
			}
			break;
		case ST_DOUBLE:
			if (c == '"') {
				if (p + 1 < end && sql[p + 1] == '"')
					p++;
				else
					st = ST_NORMAL;
			}
			break;
		case ST_LINE:
			if (c == '\n')
				st = ST_NORMAL;
			break;
		case ST_BLOCK:
			if (c == '*' && p + 1 < end && sql[p + 1] == '/') {
				st = ST_NORMAL;
				p++;
			}
			break;
		}
		p++;
	}
	if (st == ST_SINGLE || st == ST_DOUBLE) {
		snprintf(reason, rcap, "unterminated string literal");
		return -1;
	}
	if (st == ST_BLOCK) {
		snprintf(reason, rcap, "unterminated block comment");
		return -1;
	}
	if (depth != 0) {
		snprintf(reason, rcap, "unbalanced parentheses");
		return -1;
	}
	return 0;
}

/* Lightweight config-time SQL validation (no server round-trip):
	* - empty / comment-only input fails;
	* - the string is split on top-level ';' and each statement is checked for
	*   unterminated string literals/comments, unbalanced parentheses and an
	*   unrecognized leading keyword;
	* - want_select requires exactly one SELECT (the <views> bodies substitute
	*   a missing Tarantool VIEW and must be pure single SELECTs).
	* Returns 0 when valid; -1 otherwise, reason (reason_cap bytes,
	* NUL-terminated) carries a human-readable cause. */
SWITCH_DECLARE(int) tnt_sql_validate(const char *sql, int want_select,
									 char *reason, size_t reason_cap)
{
	tnt_stmt_t stmts[TNT_SQL_MAX_STMTS];
	char msg[192];
	const char *q;
	int n, i;

	if (reason && reason_cap > 0)
		reason[0] = '\0';

	if (!sql) {
		snprintf(msg, sizeof(msg), "empty SQL");
	} else {
		for (q = sql; *q && isspace((unsigned char)*q); q++)
			;
		if (!*q) {
			snprintf(msg, sizeof(msg), "empty SQL");
		} else {
			n = tnt_sql_split(sql, stmts, TNT_SQL_MAX_STMTS);
			if (n == 0) {
				snprintf(msg, sizeof(msg), "no SQL statements found");
			} else if (n == TNT_SQL_MAX_STMTS) {
				snprintf(msg, sizeof(msg), "too many statements (>%d)", TNT_SQL_MAX_STMTS);
			} else if (want_select && n != 1) {
				snprintf(msg, sizeof(msg), "expected exactly one statement, got %d", n);
			} else {
				for (i = 0; i < n; i++) {
					char tmp[160];

					if (sql_span_ok(sql, stmts[i].start, stmts[i].end,
									tmp, sizeof(tmp))) {
						snprintf(msg, sizeof(msg), "statement %d: %s", i + 1, tmp);
						break;
					}
					if (stmts[i].type == TNT_STMT_UNKNOWN) {
						snprintf(msg, sizeof(msg),
								 "statement %d: unrecognized SQL", i + 1);
						break;
					}
					if (want_select && stmts[i].type != TNT_STMT_SELECT) {
						snprintf(msg, sizeof(msg),
								 "statement %d: expected SELECT", i + 1);
						break;
					}
				}
				if (i == n)
					return 0;	/* all statements valid */
			}
		}
	}
	if (reason && reason_cap > 0)
		snprintf(reason, reason_cap, "%s", msg);
	return -1;
}

SWITCH_DECLARE(int) tnt_sql_tpl_qmarks(const char *tpl, char *out, size_t cap)
{
	size_t i, n = 0;

	if (!tpl || !out || cap == 0)
		return -1;
	for (i = 0; tpl[i]; i++) {
		char ch = (tpl[i] == TNT_SQL_TPL_MARK) ? '?' : tpl[i];

		if (n + 2 > cap)
			return -1;
		out[n++] = ch;
	}
	out[n] = '\0';
	return 0;
}

/* Read the next word at *pos, skipping whitespace and comments. Both bare
 * and double-quoted identifiers are accepted (parse_ident strips the
 * quotes); callers lowercase the result where needed. Returns 0 on
 * success, -1 when no identifier starts there. */
static int tnt_sql_next_word(const char *s, size_t len, size_t *pos,
							 char *out, size_t outsz)
{
	size_t p = skip_ws(s, len, *pos);

	if (p >= len || (!is_ident_start(s[p]) && s[p] != '"'))
		return -1;
	parse_ident(s, len, &p, out, outsz);
	*pos = p;
	return 0;
}

SWITCH_DECLARE(int) tnt_sql_create_index_info(const char *sql, size_t start, size_t end,
											  char *name, size_t name_cap, int *is_unique)
{
	size_t p;
	char w[80];

	if (is_unique)
		*is_unique = 0;
	if (!sql || !name || name_cap == 0 || start >= end)
		return -1;
	name[0] = '\0';

	p = start;
	if (tnt_sql_next_word(sql, end, &p, w, sizeof(w)) || strcmp(w, "create"))
		return -1;
	if (tnt_sql_next_word(sql, end, &p, w, sizeof(w)))
		return -1;
	if (!strcmp(w, "unique")) {
		if (is_unique)
			*is_unique = 1;
		if (tnt_sql_next_word(sql, end, &p, w, sizeof(w)))
			return -1;
	}
	if (strcmp(w, "index"))
		return -1;
	if (tnt_sql_next_word(sql, end, &p, w, sizeof(w)))
		return -1;
	if (!strcmp(w, "if")) {
		if (tnt_sql_next_word(sql, end, &p, w, sizeof(w)) || strcmp(w, "not"))
			return -1;
		if (tnt_sql_next_word(sql, end, &p, w, sizeof(w)) || strcmp(w, "exists"))
			return -1;
		if (tnt_sql_next_word(sql, end, &p, w, sizeof(w)))
			return -1;
	}
	/* w holds the (lowercased) index name; a quoted identifier keeps its
	 * case in parse_ident, so normalise for the whitelist comparison */
	{
		size_t i;

		for (i = 0; w[i]; i++)
			w[i] = (char)tolower((unsigned char)w[i]);
	}
	if (!w[0])
		return -1;
	snprintf(name, name_cap, "%s", w);
	if (tnt_sql_next_word(sql, end, &p, w, sizeof(w)) || strcmp(w, "on"))
		return -1;
	return 0;
}

/* ------------------------------------------------------------------ */
/* SELECT-list literal materialization (PREPARE typing workaround)     */
/* ------------------------------------------------------------------ */

/* Position of the first FROM keyword in a statement template, outside
 * double-quoted identifiers and comments, or SIZE_MAX when absent. The
 * template carries marker bytes instead of string literals, so only
 * "..." identifiers and line/block comments need skipping. */
static size_t tnt_sql_find_from(const char *tpl, size_t len)
{
	enum { F_NORM, F_DQ, F_LC, F_BC } st = F_NORM;
	size_t p = 0;

	while (p < len) {
		char c = tpl[p];

		switch (st) {
		case F_NORM:
			if (c == '"') {
				st = F_DQ;
			} else if (c == '-' && p + 1 < len && tpl[p + 1] == '-') {
				st = F_LC;
				p++;
			} else if (c == '/' && p + 1 < len && tpl[p + 1] == '*') {
				st = F_BC;
				p++;
			} else if ((c == 'f' || c == 'F') &&
					   (p == 0 || !is_ident_char(tpl[p - 1])) &&
					   p + 4 <= len &&
					   (tpl[p + 1] == 'r' || tpl[p + 1] == 'R') &&
					   (tpl[p + 2] == 'o' || tpl[p + 2] == 'O') &&
					   (tpl[p + 3] == 'm' || tpl[p + 3] == 'M') &&
					   (p + 4 == len || !is_ident_char(tpl[p + 4]))) {
				return p;
			}
			break;
		case F_DQ:
			if (c == '"') {
				if (p + 1 < len && tpl[p + 1] == '"') {
					p++;
				} else {
					st = F_NORM;
				}
			}
			break;
		case F_LC:
			if (c == '\n')
				st = F_NORM;
			break;
		case F_BC:
			if (c == '*' && p + 1 < len && tpl[p + 1] == '/') {
				p++;
				st = F_NORM;
			}
			break;
		}
		p++;
	}
	return SIZE_MAX;
}

SWITCH_DECLARE(int) tnt_sql_has_select_markers(const char *tpl, size_t len)
{
	size_t p = 0, from, limit;

	if (!tpl)
		return 0;
	/* only SELECT statements have a SELECT list to materialize */
	while (p < len && (tpl[p] == ' ' || tpl[p] == '\t' || tpl[p] == '\r' ||
					   tpl[p] == '\n' || tpl[p] == '\f' || tpl[p] == '\v'))
		p++;
	if (len - p < 6 ||
		!((tpl[p] == 's' || tpl[p] == 'S') &&
		  (tpl[p + 1] == 'e' || tpl[p + 1] == 'E') &&
		  (tpl[p + 2] == 'l' || tpl[p + 2] == 'L') &&
		  (tpl[p + 3] == 'e' || tpl[p + 3] == 'E') &&
		  (tpl[p + 4] == 'c' || tpl[p + 4] == 'C') &&
		  (tpl[p + 5] == 't' || tpl[p + 5] == 'T')))
		return 0;
	if (p + 6 < len && is_ident_char(tpl[p + 6]))
		return 0;	/* "selectx" is not the keyword */

	from = tnt_sql_find_from(tpl, len);
	limit = (from == SIZE_MAX) ? len : from;
	for (p = 0; p < limit; p++) {
		if (tpl[p] == TNT_SQL_TPL_MARK)
			return 1;
	}
	return 0;
}

SWITCH_DECLARE(int) tnt_sql_materialize_select(const char *tpl, tnt_sql_val_t *vals,
											   int *nvals, char *out, size_t cap)
{
	size_t p = 0, n = 0, len = strlen(tpl);
	size_t from = tnt_sql_find_from(tpl, len);
	size_t limit = (from == SIZE_MAX) ? len : from;
	int vi = 0;

	if (!tpl || !vals || !nvals || !out || cap == 0)
		return -1;

	while (p < len) {
		char c = tpl[p];

		if (c == TNT_SQL_TPL_MARK && p < limit) {
			const tnt_sql_val_t *v;

			if (vi >= *nvals)
				return -1;	/* template/vals mismatch */
			v = &vals[vi++];
			if (v->is_string) {
				size_t k;

				if (n + 1 >= cap)
					return -1;
				out[n++] = '\'';
				for (k = 0; v->text[k]; k++) {
					if (v->text[k] == '\'') {
						if (n + 2 >= cap)
							return -1;
						out[n++] = '\'';
						out[n++] = '\'';
					} else {
						if (n + 1 >= cap)
							return -1;
						out[n++] = v->text[k];
					}
				}
				if (n + 1 >= cap)
					return -1;
				out[n++] = '\'';
			} else {
				size_t k;

				for (k = 0; v->text[k]; k++) {
					if (n + 1 >= cap)
						return -1;
					out[n++] = v->text[k];
				}
			}
			p++;
			continue;
		}
		if (n + 1 >= cap)
			return -1;
		out[n++] = c;
		p++;
	}
	out[n] = '\0';

	/* compact vals: drop the materialized SELECT-list values (only after
	 * the whole scan succeeded, so a failure leaves vals untouched) */
	if (vi > 0) {
		int left = *nvals - vi;

		if (left > 0)
			memmove(vals, vals + vi, (size_t)left * sizeof(*vals));
		*nvals = left;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* SEQSCAN injection (full-scan workaround for forks without the        */
/* sql_full_scan session variable)                                      */
/* ------------------------------------------------------------------ */

#define SEQ_PUT(c) do { \
		if (n + 1 >= cap) \
			return -1; \
		out[n++] = (c); \
	} while (0)

/* 1 when the identifier at sql[q] is the SEQSCAN keyword (case-insensitive,
 * word-bounded), 0 otherwise. Used to avoid double injection. */
static int seqscan_at(const char *sql, size_t q, size_t len)
{
	if (q + 6 >= len)
		return 0;
	if (!((sql[q] == 's' || sql[q] == 'S') &&
		  (sql[q + 1] == 'e' || sql[q + 1] == 'E') &&
		  (sql[q + 2] == 'q' || sql[q + 2] == 'Q') &&
		  (sql[q + 3] == 's' || sql[q + 3] == 'S') &&
		  (sql[q + 4] == 'c' || sql[q + 4] == 'C') &&
		  (sql[q + 5] == 'a' || sql[q + 5] == 'A') &&
		  (sql[q + 6] == 'n' || sql[q + 6] == 'N')))
		return 0;
	return (q + 7 == len || !is_ident_char(sql[q + 7]));
}

SWITCH_DECLARE(int) tnt_sql_inject_seqscan(const char *sql, char *out, size_t cap)
{
	enum { S_NORM, S_SQ, S_DQ, S_LC, S_BC } st = S_NORM;
	size_t p = 0, n = 0, len = strlen(sql);
	int depth = 0;
	int top_select = 0;

	if (!sql || !out || cap == 0)
		return -1;

	/* top-level SELECT? (only such statements get SEQSCAN at depth 0) */
	{
		size_t k = 0;

		while (k < len && isspace((unsigned char)sql[k]))
			k++;
		if (len - k >= 6 &&
			!strncasecmp(sql + k, "select", 6) &&
			(k + 6 == len || !is_ident_char(sql[k + 6])))
			top_select = 1;
	}

	while (p < len) {
		char c = sql[p];

		switch (st) {
		case S_NORM:
			if (c == '\'') {
				st = S_SQ;
				SEQ_PUT(c);
			} else if (c == '"') {
				st = S_DQ;
				SEQ_PUT(c);
			} else if (c == '-' && p + 1 < len && sql[p + 1] == '-') {
				st = S_LC;
				SEQ_PUT(c);
				SEQ_PUT(sql[p + 1]);
				p++;
			} else if (c == '/' && p + 1 < len && sql[p + 1] == '*') {
				st = S_BC;
				SEQ_PUT(c);
				SEQ_PUT(sql[p + 1]);
				p++;
			} else if (c == '(') {
				depth++;
				SEQ_PUT(c);
			} else if (c == ')') {
				if (depth > 0)
					depth--;
				SEQ_PUT(c);
			} else if ((c == 'f' || c == 'F') && (top_select || depth > 0) &&
					   (p == 0 || !is_ident_char(sql[p - 1])) &&
					   p + 4 <= len &&
					   (sql[p + 1] == 'r' || sql[p + 1] == 'R') &&
					   (sql[p + 2] == 'o' || sql[p + 2] == 'O') &&
					   (sql[p + 3] == 'm' || sql[p + 3] == 'M') &&
					   (p + 4 == len || !is_ident_char(sql[p + 4]))) {
				/* FROM keyword: copy it (original case), then inject
				 * SEQSCAN before the table name (unless it is a subquery
				 * "FROM (") */
				SEQ_PUT(sql[p]);
				SEQ_PUT(sql[p + 1]);
				SEQ_PUT(sql[p + 2]);
				SEQ_PUT(sql[p + 3]);
				p += 3;
				{
					size_t q = p + 1;

					while (q < len && isspace((unsigned char)sql[q]))
						q++;
					if (q < len && sql[q] != '(' && !seqscan_at(sql, q, len)) {
						SEQ_PUT(' ');
						SEQ_PUT('S');
						SEQ_PUT('E');
						SEQ_PUT('Q');
						SEQ_PUT('S');
						SEQ_PUT('C');
						SEQ_PUT('A');
						SEQ_PUT('N');
					}
				}
			} else if ((c == 'j' || c == 'J') && (top_select || depth > 0) &&
					   (p == 0 || !is_ident_char(sql[p - 1])) &&
					   p + 4 <= len &&
					   (sql[p + 1] == 'o' || sql[p + 1] == 'O') &&
					   (sql[p + 2] == 'i' || sql[p + 2] == 'I') &&
					   (sql[p + 3] == 'n' || sql[p + 3] == 'N') &&
					   (p + 4 == len || !is_ident_char(sql[p + 4]))) {
				/* JOIN keyword: copy it (original case), then inject
				 * SEQSCAN before the table name */
				SEQ_PUT(sql[p]);
				SEQ_PUT(sql[p + 1]);
				SEQ_PUT(sql[p + 2]);
				SEQ_PUT(sql[p + 3]);
				p += 3;
				{
					size_t q = p + 1;

					while (q < len && isspace((unsigned char)sql[q]))
						q++;
					if (q < len && sql[q] != '(' && !seqscan_at(sql, q, len)) {
						SEQ_PUT(' ');
						SEQ_PUT('S');
						SEQ_PUT('E');
						SEQ_PUT('Q');
						SEQ_PUT('S');
						SEQ_PUT('C');
						SEQ_PUT('A');
						SEQ_PUT('N');
					}
				}
			} else {
				SEQ_PUT(c);
			}
			break;
		case S_SQ:
			SEQ_PUT(c);
			if (c == '\'') {
				if (p + 1 < len && sql[p + 1] == '\'') {
					SEQ_PUT(sql[p + 1]);
					p++;
				} else {
					st = S_NORM;
				}
			}
			break;
		case S_DQ:
			SEQ_PUT(c);
			if (c == '"') {
				if (p + 1 < len && sql[p + 1] == '"') {
					SEQ_PUT(sql[p + 1]);
					p++;
				} else {
					st = S_NORM;
				}
			}
			break;
		case S_LC:
			SEQ_PUT(c);
			if (c == '\n')
				st = S_NORM;
			break;
		case S_BC:
			SEQ_PUT(c);
			if (c == '*' && p + 1 < len && sql[p + 1] == '/') {
				SEQ_PUT(sql[p + 1]);
				p++;
				st = S_NORM;
			}
			break;
		}
		p++;
	}
	out[n] = '\0';
	return 0;
}

#undef SEQ_PUT
