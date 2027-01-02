#!/usr/bin/env python3
"""Expose a raw QSEECOM SCM call from the mainline qcom_scm driver.

The dagu legacy /dev/qseecom compat driver needs QSEECOM SCM calls that
mainline does not export (APP_START, APP_SHUTDOWN, LOAD_SERVICES_IMAGE and
APP_LOOKUP with arbitrary parameters).  All of them can be issued through
the existing internal qcom_scm_qseecom_call() helper, so add a small
non-static wrapper right after qcom_scm_qseecom_app_send().  Built-in
linking works without EXPORT_SYMBOL.

Idempotent.
"""
from __future__ import annotations

import sys
from pathlib import Path

MARKER = "qcom_scm_qseecom_raw_call"

ANCHOR = "EXPORT_SYMBOL_GPL(qcom_scm_qseecom_app_send);\n"

FUNC = '''
/*
 * Raw QSEECOM SCM call used by the dagu legacy /dev/qseecom compat driver.
 * Returns the SCM transport status; res[0..2] receive the TZ response
 * triple (result, resp_type, data).  Callers must check res[0] for
 * QSEECOM_RESULT_SUCCESS.
 */
int qcom_scm_qseecom_raw_call(u32 owner, u32 svc, u32 cmd, u32 arginfo,
			      const u64 *args, unsigned int nargs, u64 *res)
{
	struct qcom_scm_desc desc = {};
	struct qcom_scm_qseecom_resp r = {};
	unsigned int i;
	int status;

	desc.owner = owner;
	desc.svc = svc;
	desc.cmd = cmd;
	desc.arginfo = arginfo;
	for (i = 0; i < nargs && i < MAX_QCOM_SCM_ARGS; i++)
		desc.args[i] = args[i];

	status = qcom_scm_qseecom_call(&desc, &r);
	if (res) {
		res[0] = r.result;
		res[1] = r.resp_type;
		res[2] = r.data;
	}
	return status;
}
'''


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <kernel-src>", file=sys.stderr)
        return 2
    p = Path(sys.argv[1]) / "drivers/firmware/qcom/qcom_scm.c"
    if not p.is_file():
        raise SystemExit(f"error: missing {p}")
    text = p.read_text(encoding="utf-8")
    if MARKER in text:
        print("qcom_scm.c: raw qseecom call already present")
        return 0
    if text.count(ANCHOR) != 1:
        raise SystemExit(
            f"error: {p}: anchor not unique (found {text.count(ANCHOR)})"
        )
    p.write_bytes(text.replace(ANCHOR, ANCHOR + FUNC, 1).encode("utf-8"))
    print("qcom_scm.c: added qcom_scm_qseecom_raw_call")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
