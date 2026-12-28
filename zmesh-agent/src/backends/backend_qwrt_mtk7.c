/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * backend_qwrt_mtk7.c — Isolated adapter for MTK 7.x closed-source mtwifi/DBDC
 * drivers (e.g. mt7915 on Xiaomi CR660X).
 *
 * Kept in its own translation unit so the shared QWRT radio probe, stainfo
 * parser and STA collection logic remain unchanged for every other device.
 * The caller activates these helpers only when zmesh_qwrt_mtk7_detect() matches.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_backend_qwrt_mtk7.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Zero-initialized .bss scratch keeps stack frames small (<= 1536 B). */
static char s_mtk7_stdout[1500];
static char s_mtk7_dmesg[16384];
static char s_mtk7_norm[4096];

bool zmesh_qwrt_mtk7_detect(const struct zmesh_qwrt_board_info *bi)
{
	/* Closed-source MTK 7.x mtwifi/DBDC stack: iwpriv + l1profile.dat +
	 * /sys/module/mt_wifi, no mwctl (Logan uses mwctl, mt76 uses mac80211). */
	return (bi != NULL &&
		bi->has_iwpriv &&
		!bi->has_mwctl &&
		bi->has_mt_wifi &&
		bi->l1profile_path[0] != '\0' &&
		bi->mtk_radio_count > 0U);
}

void zmesh_qwrt_mtk7_probe_live_radio(struct zmesh_radio_ir *r,
				      const struct zmesh_qwrt_mtk7_io *io)
{
	const char *argv[] = { "iwconfig", "", NULL };
	char *line, *save = NULL;
	int exit_code = 0;
	size_t i;

	if (!r || !r->ifname[0] || !io || !io->exec || io->dry_run)
		return;
	argv[1] = r->ifname;
	if (io->exec(argv, 1200U, s_mtk7_stdout, sizeof(s_mtk7_stdout),
		     &exit_code, io->priv) != ZMESH_OK || exit_code != 0)
		return;
	for (line = strtok_r(s_mtk7_stdout, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		const char *p;

		line += strspn(line, " \t");
		p = strstr(line, "ESSID:");
		if (p) {
			const char *q = p + 6U;
			if (*q == '"') {
				const char *end = strchr(q + 1U, '"');
				size_t len = end ? (size_t)(end - (q + 1U)) : strlen(q + 1U);
				char essid[33];

				if (len > 32U)
					len = 32U;
				memcpy(essid, q + 1U, len);
				essid[len] = '\0';
				for (i = 0U; i < len; ++i) {
					if ((unsigned char)essid[i] < 0x20U ||
					    (unsigned char)essid[i] == 0x7fU)
						break;
				}
				if (len > 0U && i == len)
					(void)snprintf(r->ssid, sizeof(r->ssid), "%s", essid);
			}
			continue;
		}
		p = strstr(line, "Channel=");
		if (p) {
			int ch = atoi(p + 8U);

			if (ch > 0 && ch <= 233)
				r->channel = (uint8_t)ch;
		}
	}
}

static double mtk7_dmesg_last_ts(const char *text)
{
	const char *p = text;
	double last = 0.0;

	if (!text)
		return 0.0;
	while ((p = strchr(p, '[')) != NULL) {
		double ts = 0.0;

		if ((p == text || p[-1] == '\n') && sscanf(p + 1U, "%lf", &ts) == 1 &&
		    ts > last)
			last = ts;
		p++;
	}
	return last;
}

/* Append one token to `out`, rewriting `<tx>/<rx>` Mbps rate pairs into
 * `<tx>M <rx>M` so the shared zmesh_qwrt_parse_mtk_stainfo() can consume them
 * without any change to the common parser. */
static void mtk7_append_token(char *out, size_t cap, size_t *len,
			      const char *tok, size_t tlen, bool *first_on_line)
{
	char *slash = NULL;
	unsigned long va, vb;
	char *ea = NULL, *eb = NULL;
	char a[24], b[24];
	char repl[56];
	int rn;

	if (tlen == 0U || tlen >= sizeof(a))
		goto plain;
	memcpy(a, tok, tlen);
	a[tlen] = '\0';
	slash = strchr(a, '/');
	if (!slash || slash == a || slash == a + tlen - 1U)
		goto plain;
	(void)snprintf(b, sizeof(b), "%s", slash + 1U);
	*slash = '\0';
	va = strtoul(a, &ea, 10);
	vb = strtoul(b, &eb, 10);
	if (!ea || !eb || *ea != '\0' || *eb != '\0' ||
	    va == 0UL || vb == 0UL || va > 10000UL || vb > 10000UL)
		goto plain;
	rn = snprintf(repl, sizeof(repl), "%luM %luM", va, vb);
	if (rn <= 0 || (size_t)rn >= sizeof(repl))
		goto plain;
	if (*first_on_line) {
		*first_on_line = false;
	} else if (*len + 1U < cap) {
		out[(*len)++] = ' ';
	}
	if (*len + (size_t)rn < cap) {
		memcpy(out + *len, repl, (size_t)rn);
		*len += (size_t)rn;
	}
	return;

plain:
	if (tlen >= cap)
		tlen = (cap > 1U) ? (cap - 1U) : 0U;
	if (*first_on_line) {
		*first_on_line = false;
	} else if (*len + 1U < cap) {
		out[(*len)++] = ' ';
	}
	if (tlen > 0U && *len + tlen < cap) {
		memcpy(out + *len, tok, tlen);
		*len += tlen;
	}
}

/* MTK 7.x prints `iwpriv <raX> show stainfo` line-by-line into the kernel log.
 * Reassemble the last MacTable dump into one line per associated STA. */
static void mtk7_normalize_dmesg_stainfo(const char *text, char *out, size_t cap,
					 double after_ts)
{
	const char *marker = "Dump MacTable entries info";
	const char *p = text, *last = NULL;
	size_t out_len = 0U;
	bool in_sta = false, first_on_line = true;

	if (!text || !out || cap < 2U)
		return;
	out[0] = '\0';
	while ((p = strstr(p, marker)) != NULL) {
		last = p;
		p += strlen(marker);
	}
	if (!last) {
		last = strstr(text, "MAC               MODE");
		if (!last)
			return;
	}

	p = last;
	while (*p != '\0') {
		const char *eol = strchr(p, '\n');
		size_t llen = eol ? (size_t)(eol - p) : strlen(p);
		char raw[256];
		const char *s = raw, *e;
		size_t clen;
		uint8_t mac[6];

		if (llen >= sizeof(raw))
			llen = sizeof(raw) - 1U;
		memcpy(raw, p, llen);
		raw[llen] = '\0';
		p = eol ? (eol + 1) : (p + llen);

		if (raw[0] == '[') {
			double ts = 0.0;

			if (sscanf(raw + 1U, "%lf", &ts) == 1 && ts < after_ts)
				continue;
		}
		if (s[0] == '[') {
			const char *rb = strchr(s, ']');

			if (rb) {
				s = rb + 1;
				while (*s == ' ')
					s++;
			}
		}
		e = s + strlen(s);
		while (e > s && (e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'))
			e--;
		if (e == s)
			continue;
		clen = (size_t)(e - s);

		if ((clen >= 8U && strncmp(s, "sta_cnt=", 8U) == 0) ||
		    (clen >= 10U && strncmp(s, "apcli_cnt=", 10U) == 0) ||
		    (clen >= 9U && strncmp(s, "rept_cnt=", 9U) == 0))
			break;
		if (clen >= 3U && strncmp(s, "MAC", 3U) == 0 &&
		    strstr(s, "MODE") != NULL)
			continue;
		if ((clen >= 7U && strncmp(s, "MaxCap:", 7U) == 0) ||
		    (clen >= 18U && strncmp(s, "HT Operating Mode:", 18U) == 0) ||
		    (clen >= 4U && strncmp(s, "HTC_", 4U) == 0) ||
		    (clen >= 5U && strncmp(s, "wdev:", 5U) == 0) ||
		    (clen >= 7U && strncmp(s, "i/btwt=", 7U) == 0) ||
		    (clen >= 5U && strncmp(s, "Time:", 5U) == 0))
			continue;

		if (clen >= 17U && s[2] == ':' &&
		    zmesh_parse_mac(s, mac) && !zmesh_mac_is_zero(mac)) {
			if (in_sta && out_len + 1U < cap)
				out[out_len++] = '\n';
			in_sta = true;
			first_on_line = true;
		} else if (!in_sta) {
			continue;
		}

		/* Emit whitespace-separated tokens, normalizing Mbps rate pairs. */
		{
			const char *t = s;

			while (t < e && out_len + 1U < cap) {
				const char *ts, *te;

				while (t < e && (*t == ' ' || *t == '\t'))
					t++;
				if (t >= e)
					break;
				ts = t;
				while (t < e && *t != ' ' && *t != '\t')
					t++;
				te = t;
				mtk7_append_token(out, cap, &out_len, ts,
						  (size_t)(te - ts), &first_on_line);
			}
		}
	}
	out[out_len] = '\0';
}

zmesh_err_t zmesh_qwrt_mtk7_collect_stas(const struct zmesh_qwrt_board_info *bi,
					 const struct zmesh_radio_ir *radios,
					 size_t radio_count,
					 struct zmesh_sta_metric_ir *stas,
					 size_t max_stas,
					 size_t *count_out,
					 const struct zmesh_qwrt_mtk7_io *io)
{
	size_t total = 0U, i;

	if (count_out)
		*count_out = 0U;
	if (!bi || !radios || !stas || max_stas == 0U || !io || !io->exec)
		return ZMESH_ERR_INVAL;
	if (io->dry_run)
		return ZMESH_OK;

	for (i = 0U; i < radio_count && total < max_stas; ++i) {
		const struct zmesh_radio_ir *r = &radios[i];
		const char *const argv_st[] = {
			"iwpriv", r->ifname, "stainfo", NULL
		};
		const char *const argv_show[] = {
			"iwpriv", r->ifname, "show", "stainfo", NULL
		};
		const char *const argv_dmesg_before[] = {
			"sh", "-c", "dmesg | tail -n 5", NULL
		};
		const char *const argv_dmesg[] = {
			"sh", "-c", "dmesg | tail -n 120", NULL
		};
		int ec = 0;
		size_t n;

		if (r->aux_iot || !r->ifname[0] || !bi->has_iwpriv)
			continue;

		n = 0U;
		if (io->exec(argv_st, 1500U, s_mtk7_stdout, sizeof(s_mtk7_stdout),
			     &ec, io->priv) == ZMESH_OK) {
			n = zmesh_qwrt_parse_mtk_stainfo(
				s_mtk7_stdout, r->ifname, r->bssid,
				r->band, stas + total, max_stas - total);
		}
		if (n == 0U) {
			double before_ts = 0.0;

			if (io->exec(argv_dmesg_before, 1500U, s_mtk7_dmesg,
				     sizeof(s_mtk7_dmesg), &ec, io->priv) == ZMESH_OK)
				before_ts = mtk7_dmesg_last_ts(s_mtk7_dmesg);
			if (io->exec(argv_show, 1500U, s_mtk7_stdout,
				     sizeof(s_mtk7_stdout), &ec, io->priv) == ZMESH_OK) {
				n = zmesh_qwrt_parse_mtk_stainfo(
					s_mtk7_stdout, r->ifname, r->bssid,
					r->band, stas + total, max_stas - total);
				/* The driver prints MacTable to the kernel log
				 * asynchronously: poll briefly and allow 0.2s of
				 * timestamp skew before giving up. */
				if (n == 0U) {
					int attempt;

					for (attempt = 0; attempt < 4; ++attempt) {
						struct timespec pause = { 0, 30000000L };

						if (attempt > 0)
							nanosleep(&pause, NULL);
						if (io->exec(argv_dmesg, 1500U,
							     s_mtk7_dmesg,
							     sizeof(s_mtk7_dmesg),
							     &ec, io->priv) != ZMESH_OK)
							break;
						mtk7_normalize_dmesg_stainfo(
							s_mtk7_dmesg, s_mtk7_norm,
							sizeof(s_mtk7_norm),
							before_ts - 0.2);
						n = zmesh_qwrt_parse_mtk_stainfo(
							s_mtk7_norm, r->ifname,
							r->bssid, r->band,
							stas + total,
							max_stas - total);
						if (n > 0U)
							break;
					}
				}
			}
		}
		total += n;
	}

	/* MTK DBDC chips expose one shared MacTable: `ra0` and `rax0` dumps may
	 * return the same STA. Deduplicate by MAC only for this adapter. */
	{
		size_t o, c, uniq = 0U;

		for (c = 0U; c < total; ++c) {
			bool dup = false;

			for (o = 0U; o < uniq; ++o) {
				if (memcmp(stas[o].mac, stas[c].mac, 6U) == 0) {
					stas[o] = stas[c];
					dup = true;
					break;
				}
			}
			if (!dup)
				stas[uniq++] = stas[c];
		}
		total = uniq;
	}

	if (count_out)
		*count_out = total;
	return ZMESH_OK;
}
