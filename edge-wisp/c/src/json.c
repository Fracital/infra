/*
 * json.c - Minimal zero-dependency RFC 8259 JSON parser.
 */
#include "edgenetd.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JSON_MAX_DEPTH 64

typedef struct json_parser {
	const char *s;
	size_t len;
	size_t pos;
	int depth;
	char *err;
	size_t err_cap;
} json_parser;

static void jerr(json_parser *p, const char *msg) {
	if (p->err && p->err_cap > 0 && p->err[0] == '\0') {
		snprintf(p->err, p->err_cap, "%s at offset %zu", msg, p->pos);
	}
}

static void skip_ws(json_parser *p) {
	while (p->pos < p->len) {
		unsigned char c = (unsigned char)p->s[p->pos];
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
			p->pos++;
		} else {
			break;
		}
	}
}

static en_json *jalloc(en_json_type type) {
	en_json *j = (en_json *)calloc(1, sizeof(*j));
	if (j) j->type = type;
	return j;
}

void en_json_free(en_json *j) {
	if (!j) return;
	free(j->key);
	if (j->type == EN_JSON_STRING) {
		free(j->v.str.s);
	} else if (j->type == EN_JSON_ARRAY || j->type == EN_JSON_OBJECT) {
		for (size_t i = 0; i < j->v.arr.count; i++) {
			en_json_free(j->v.arr.items[i]);
		}
		free(j->v.arr.items);
	}
	free(j);
}

static bool jpush(en_json *parent, en_json *child) {
	if (parent->v.arr.count == parent->v.arr.cap) {
		size_t ncap = parent->v.arr.cap ? parent->v.arr.cap * 2 : 8;
		en_json **nitems = (en_json **)realloc(parent->v.arr.items, ncap * sizeof(*nitems));
		if (!nitems) return false;
		parent->v.arr.items = nitems;
		parent->v.arr.cap = ncap;
	}
	parent->v.arr.items[parent->v.arr.count++] = child;
	return true;
}

static int hex_val(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static bool parse_raw_string(json_parser *p, char **out, size_t *out_len) {
	if (p->pos >= p->len || p->s[p->pos] != '"') {
		jerr(p, "expected '\"'");
		return false;
	}
	p->pos++;
	size_t cap = 32;
	size_t n = 0;
	char *buf = (char *)malloc(cap);
	if (!buf) return false;

	while (p->pos < p->len) {
		unsigned char c = (unsigned char)p->s[p->pos++];
		if (c == '"') {
			buf[n] = '\0';
			*out = buf;
			if (out_len) *out_len = n;
			return true;
		}
		if (c < 0x20) {
			free(buf);
			jerr(p, "unescaped control character in string");
			return false;
		}
		if (n + 8 >= cap) {
			cap *= 2;
			char *nb = (char *)realloc(buf, cap);
			if (!nb) {
				free(buf);
				return false;
			}
			buf = nb;
		}
		if (c != '\\') {
			buf[n++] = (char)c;
			continue;
		}
		if (p->pos >= p->len) {
			free(buf);
			jerr(p, "unterminated escape");
			return false;
		}
		char esc = p->s[p->pos++];
		switch (esc) {
		case '"':
		case '\\':
		case '/':
			buf[n++] = esc;
			break;
		case 'b':
			buf[n++] = '\b';
			break;
		case 'f':
			buf[n++] = '\f';
			break;
		case 'n':
			buf[n++] = '\n';
			break;
		case 'r':
			buf[n++] = '\r';
			break;
		case 't':
			buf[n++] = '\t';
			break;
		case 'u': {
			if (p->pos + 4 > p->len) {
				free(buf);
				jerr(p, "short \\u escape");
				return false;
			}
			unsigned cp = 0;
			for (int i = 0; i < 4; i++) {
				int h = hex_val(p->s[p->pos++]);
				if (h < 0) {
					free(buf);
					jerr(p, "invalid hex in \\u escape");
					return false;
				}
				cp = (cp << 4) | (unsigned)h;
			}
			if (cp < 0x80) {
				buf[n++] = (char)cp;
			} else if (cp < 0x800) {
				buf[n++] = (char)(0xC0 | (cp >> 6));
				buf[n++] = (char)(0x80 | (cp & 0x3F));
			} else {
				buf[n++] = (char)(0xE0 | (cp >> 12));
				buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
				buf[n++] = (char)(0x80 | (cp & 0x3F));
			}
			break;
		}
		default:
			free(buf);
			jerr(p, "invalid escape sequence");
			return false;
		}
	}
	free(buf);
	jerr(p, "unterminated string");
	return false;
}

static en_json *parse_value(json_parser *p);

static en_json *parse_array(json_parser *p) {
	p->pos++; /* '[' */
	en_json *arr = jalloc(EN_JSON_ARRAY);
	if (!arr) return NULL;
	skip_ws(p);
	if (p->pos < p->len && p->s[p->pos] == ']') {
		p->pos++;
		return arr;
	}
	while (p->pos < p->len) {
		en_json *item = parse_value(p);
		if (!item || !jpush(arr, item)) {
			en_json_free(item);
			en_json_free(arr);
			return NULL;
		}
		skip_ws(p);
		if (p->pos < p->len && p->s[p->pos] == ',') {
			p->pos++;
			skip_ws(p);
			continue;
		}
		if (p->pos < p->len && p->s[p->pos] == ']') {
			p->pos++;
			return arr;
		}
		jerr(p, "expected ',' or ']'");
		en_json_free(arr);
		return NULL;
	}
	jerr(p, "unterminated array");
	en_json_free(arr);
	return NULL;
}

static en_json *parse_object(json_parser *p) {
	p->pos++; /* '{' */
	en_json *obj = jalloc(EN_JSON_OBJECT);
	if (!obj) return NULL;
	skip_ws(p);
	if (p->pos < p->len && p->s[p->pos] == '}') {
		p->pos++;
		return obj;
	}
	while (p->pos < p->len) {
		skip_ws(p);
		char *key = NULL;
		if (!parse_raw_string(p, &key, NULL)) {
			en_json_free(obj);
			return NULL;
		}
		skip_ws(p);
		if (p->pos >= p->len || p->s[p->pos] != ':') {
			free(key);
			jerr(p, "expected ':'");
			en_json_free(obj);
			return NULL;
		}
		p->pos++;
		en_json *val = parse_value(p);
		if (!val) {
			free(key);
			en_json_free(obj);
			return NULL;
		}
		val->key = key;
		if (!jpush(obj, val)) {
			en_json_free(val);
			en_json_free(obj);
			return NULL;
		}
		skip_ws(p);
		if (p->pos < p->len && p->s[p->pos] == ',') {
			p->pos++;
			continue;
		}
		if (p->pos < p->len && p->s[p->pos] == '}') {
			p->pos++;
			return obj;
		}
		jerr(p, "expected ',' or '}'");
		en_json_free(obj);
		return NULL;
	}
	jerr(p, "unterminated object");
	en_json_free(obj);
	return NULL;
}

static en_json *parse_number(json_parser *p) {
	size_t start = p->pos;
	bool is_float = false;
	if (p->pos < p->len && p->s[p->pos] == '-') p->pos++;
	if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) {
		jerr(p, "invalid number");
		return NULL;
	}
	if (p->s[p->pos] == '0') {
		p->pos++;
	} else {
		while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos])) p->pos++;
	}
	if (p->pos < p->len && p->s[p->pos] == '.') {
		is_float = true;
		p->pos++;
		if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) {
			jerr(p, "invalid fractional number");
			return NULL;
		}
		while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos])) p->pos++;
	}
	if (p->pos < p->len && (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
		is_float = true;
		p->pos++;
		if (p->pos < p->len && (p->s[p->pos] == '+' || p->s[p->pos] == '-')) p->pos++;
		if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) {
			jerr(p, "invalid exponent");
			return NULL;
		}
		while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos])) p->pos++;
	}
	size_t nlen = p->pos - start;
	if (nlen >= 64) {
		jerr(p, "number too long");
		return NULL;
	}
	char tmp[64];
	memcpy(tmp, p->s + start, nlen);
	tmp[nlen] = '\0';

	if (!is_float) {
		errno = 0;
		char *end = NULL;
		if (tmp[0] != '-') {
			unsigned long long uv = strtoull(tmp, &end, 10);
			if (errno == 0 && end && *end == '\0') {
				en_json *j = jalloc(EN_JSON_INT);
				if (!j) return NULL;
				/* Store unsigned values > INT64_MAX as bit-cast int64_t (e.g. 64-bit scores in warp_vectors.json) */
				j->v.i = (int64_t)uv;
				return j;
			}
		} else {
			long long sv = strtoll(tmp, &end, 10);
			if (errno == 0 && end && *end == '\0') {
				en_json *j = jalloc(EN_JSON_INT);
				if (!j) return NULL;
				j->v.i = (int64_t)sv;
				return j;
			}
		}
	}
	errno = 0;
	char *end = NULL;
	double dv = strtod(tmp, &end);
	if (errno != 0 || !end || *end != '\0') {
		jerr(p, "number out of range");
		return NULL;
	}
	en_json *j = jalloc(EN_JSON_DOUBLE);
	if (!j) return NULL;
	j->v.d = dv;
	return j;
}

static en_json *parse_value(json_parser *p) {
	skip_ws(p);
	if (p->pos >= p->len) {
		jerr(p, "unexpected end of input");
		return NULL;
	}
	if (p->depth >= JSON_MAX_DEPTH) {
		jerr(p, "maximum nesting depth exceeded");
		return NULL;
	}
	char c = p->s[p->pos];
	if (c == '{') {
		p->depth++;
		en_json *r = parse_object(p);
		p->depth--;
		return r;
	}
	if (c == '[') {
		p->depth++;
		en_json *r = parse_array(p);
		p->depth--;
		return r;
	}
	if (c == '"') {
		char *str = NULL;
		size_t slen = 0;
		if (!parse_raw_string(p, &str, &slen)) return NULL;
		en_json *j = jalloc(EN_JSON_STRING);
		if (!j) {
			free(str);
			return NULL;
		}
		j->v.str.s = str;
		j->v.str.len = slen;
		return j;
	}
	if (c == 't' && p->pos + 4 <= p->len && memcmp(p->s + p->pos, "true", 4) == 0) {
		p->pos += 4;
		en_json *j = jalloc(EN_JSON_BOOL);
		if (j) j->v.b = true;
		return j;
	}
	if (c == 'f' && p->pos + 5 <= p->len && memcmp(p->s + p->pos, "false", 5) == 0) {
		p->pos += 5;
		en_json *j = jalloc(EN_JSON_BOOL);
		if (j) j->v.b = false;
		return j;
	}
	if (c == 'n' && p->pos + 4 <= p->len && memcmp(p->s + p->pos, "null", 4) == 0) {
		p->pos += 4;
		return jalloc(EN_JSON_NULL);
	}
	if (c == '-' || isdigit((unsigned char)c)) {
		return parse_number(p);
	}
	jerr(p, "unexpected token");
	return NULL;
}

en_json *en_json_parse(const char *src, size_t len, char *err, size_t err_cap) {
	if (err && err_cap > 0) err[0] = '\0';
	if (!src) {
		if (err && err_cap > 0) snprintf(err, err_cap, "null input");
		return NULL;
	}
	json_parser p = {.s = src, .len = len, .pos = 0, .depth = 0, .err = err, .err_cap = err_cap};
	en_json *root = parse_value(&p);
	if (!root) return NULL;
	skip_ws(&p);
	if (p.pos != p.len) {
		jerr(&p, "trailing garbage");
		en_json_free(root);
		return NULL;
	}
	return root;
}

const en_json *en_json_get(const en_json *obj, const char *key) {
	if (!obj || obj->type != EN_JSON_OBJECT || !key) return NULL;
	for (size_t i = 0; i < obj->v.arr.count; i++) {
		const en_json *it = obj->v.arr.items[i];
		if (it && it->key && strcmp(it->key, key) == 0) {
			return it;
		}
	}
	return NULL;
}

const char *en_json_str(const en_json *j) {
	if (!j || j->type != EN_JSON_STRING) return NULL;
	return j->v.str.s;
}

bool en_json_is_int(const en_json *j, int64_t *out) {
	if (!j || j->type != EN_JSON_INT) return false;
	if (out) *out = j->v.i;
	return true;
}

bool en_json_is_bool(const en_json *j, bool *out) {
	if (!j || j->type != EN_JSON_BOOL) return false;
	if (out) *out = j->v.b;
	return true;
}
