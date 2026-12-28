/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_backend_qwrt_mtk7.h — Isolated adapter for MTK 7.x closed-source
 * mtwifi/DBDC drivers (e.g. mt7915 on Xiaomi CR660X).
 *
 * These drivers differ from standard QWRT MTK stacks in two ways:
 *   - `iwpriv <raX> show stainfo` prints the MacTable into the kernel log
 *     instead of returning it on stdout, and DBDC radios share one table;
 *   - runtime SSID/channel changes are applied with `iwpriv` without being
 *     written back to the `.dat` profile.
 *
 * All quirks live in this translation unit and are only activated when
 * zmesh_qwrt_mtk7_detect() matches; other QWRT dialects keep their original
 * probe/parse/collect paths untouched.
 */
#ifndef ZMESH_BACKEND_QWRT_MTK7_H
#define ZMESH_BACKEND_QWRT_MTK7_H

#include "zmesh_agent.h"
#include "zmesh_backend_qwrt.h"
#include "zmesh_ir.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef zmesh_err_t (*zmesh_qwrt_mtk7_exec_fn)(const char *const argv[],
					       uint32_t timeout_ms,
					       char *out_stdout,
					       size_t out_cap,
					       int *out_exit_code,
					       void *priv);

struct zmesh_qwrt_mtk7_io {
	zmesh_qwrt_mtk7_exec_fn exec;
	void                   *priv;
	bool                    dry_run;
};

/* True only for closed-source MTK 7.x mtwifi/DBDC (iwpriv + l1profile.dat,
 * no mwctl). Excludes Logan (mwctl), QCA, Broadcom and open-source mt76. */
bool zmesh_qwrt_mtk7_detect(const struct zmesh_qwrt_board_info *bi);

/* Override .dat-derived SSID/channel with live `iwconfig` values. */
void zmesh_qwrt_mtk7_probe_live_radio(struct zmesh_radio_ir *r,
				      const struct zmesh_qwrt_mtk7_io *io);

/* Collect associated STAs via dmesg MacTable dump and deduplicate DBDC. */
zmesh_err_t zmesh_qwrt_mtk7_collect_stas(const struct zmesh_qwrt_board_info *bi,
					 const struct zmesh_radio_ir *radios,
					 size_t radio_count,
					 struct zmesh_sta_metric_ir *stas,
					 size_t max_stas,
					 size_t *count_out,
					 const struct zmesh_qwrt_mtk7_io *io);

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_BACKEND_QWRT_MTK7_H */
