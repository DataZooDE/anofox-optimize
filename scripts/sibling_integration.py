#!/usr/bin/env python3
"""Do the sibling DataZooDE extensions' outputs feed anofox_optimize's families?

An ONLINE, manual check, kept out of the self-contained suite (test/sql) and out
of CI: it downloads released siblings. Each test/sql_integration/*.sql file is a
realistic flow from a sibling's output into an optimize family:

  bom_similarity.sql           anofox_similarity's bom_explosion_multilevel -> opt_lotsize_by(bom_data := ...)
  forecast_demand.sql          anofox_forecast's ts_forecast_by -> lotsize demand, and its interval as scenarios
  wagner_whitin_inventory.sql  anofox_inventory's inv_wagner_whitin vs opt_lotsize_exact on one instance

A file names the siblings it needs in a header line

    -- siblings: anofox_similarity FROM community, anofox_inventory FROM 'http://get.erpl.io'

and LOADs them itself. Its assertions are rows with the columns (assertion, ok);
the file passes when it runs without error and every ok is true.

    python3 scripts/sibling_integration.py \\
        build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension

The DuckDB CLI is downloaded (--duckdb-version, default v1.5.6) unless --duckdb
names one. Each file runs in a fresh `duckdb -unsigned -json` process with a
private HOME, so the siblings are installed afresh. A sibling that cannot be
installed (no network, not published for this DuckDB version) makes its file
SKIP-NETWORK, which does not fail the run. A LOCAL build's version string is a
commit hash, which DuckDB refuses to load next to a released CLI unless
--allow-metadata-mismatch sets allow_extensions_metadata_mismatch first.
Telemetry is off. Exit status 1 when any file fails.
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from smoke_test import _download_duckdb_cli  # noqa: E402  # pyright: ignore[reportMissingImports]

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_DIR = os.path.join(ROOT, "test", "sql_integration")
SIBLINGS_RE = re.compile(r"^--\s*siblings:\s*(.+)$", re.MULTILINE)


def siblings(sql: str) -> list[tuple[str, str]]:
    """The `-- siblings:` header → [(extension, repository clause)]."""
    m = SIBLINGS_RE.search(sql)
    if not m:
        return []
    out = []
    for part in m.group(1).split(","):
        name, _, repo = part.strip().partition(" FROM ")
        out.append((name.strip(), repo.strip()))
    return out


def json_arrays(stdout: str) -> list[list]:
    """Every JSON array the CLI printed (one per result set in -json mode)."""
    found, dec, i = [], json.JSONDecoder(), 0
    while (j := stdout.find("[", i)) >= 0:
        try:
            parsed, i = dec.raw_decode(stdout, j)
            if isinstance(parsed, list):
                found.append(parsed)
        except ValueError:
            i = j + 1
    return found


class Runner:
    def __init__(self, duckdb: str, ext: str, home: str, mismatch: bool):
        self.duckdb, self.ext, self.home, self.mismatch = duckdb, ext, home, mismatch

    def run(self, sql: str) -> tuple[int, str, str]:
        prefix = "SET allow_extensions_metadata_mismatch = true;\n" if self.mismatch else ""
        env = dict(os.environ, HOME=self.home, USERPROFILE=self.home, DATAZOO_DISABLE_TELEMETRY="1")
        p = subprocess.run([self.duckdb, "-unsigned", "-json", "-c", prefix + sql],
                           capture_output=True, text=True, env=env, timeout=900)
        return p.returncode, p.stdout or "", p.stderr or ""

    def install(self, needed: list[tuple[str, str]]) -> tuple[bool, str]:
        """INSTALL the optimize artifact and the file's siblings → (ok, error)."""
        code, out, err = self.run(f"INSTALL '{self.ext}';")
        if code != 0:
            raise SystemExit(f"Sibling integration FAILED: could not install {self.ext}\n{out}{err}")
        for name, repo in needed:
            code, out, err = self.run(f"INSTALL {name}" + (f" FROM {repo}" if repo else "") + ";")
            if code != 0:
                return False, f"{name}: {(out + err).strip().splitlines()[0][:400] if (out + err).strip() else code}"
        return True, ""

    def versions(self, names: list[str]) -> str:
        quoted = ", ".join(f"'{n}'" for n in names)
        _, out, _ = self.run("SELECT extension_name AS n, extension_version AS v FROM duckdb_extensions() "
                             f"WHERE installed AND extension_name IN ({quoted}) ORDER BY 1;")
        rows = (json_arrays(out) or [[]])[-1]
        return ", ".join(f"{r['n']} {r['v']}" for r in rows if isinstance(r, dict))

    def check_file(self, path: str) -> str:
        """Run one file → 'PASS', 'FAIL' or 'SKIP-NETWORK', printing the detail."""
        sql = open(path, encoding="utf-8").read()
        needed = siblings(sql)
        name = os.path.basename(path)
        ok, why = self.install(needed)
        if not ok:
            print(f"SKIP-NETWORK {name}\n    could not install {why}")
            return "SKIP-NETWORK"
        print(f"{name}  ({self.versions(['anofox_optimize'] + [n for n, _ in needed])})")
        code, out, err = self.run(sql)
        rows = [r for arr in json_arrays(out) for r in arr
                if isinstance(r, dict) and set(r) == {"assertion", "ok"}]
        for r in rows:
            print(f"    {'ok  ' if r['ok'] is True else 'FAIL'} {r['assertion']}")
        failed = [r for r in rows if r["ok"] is not True]
        if code != 0:
            print(f"    ERROR (exit {code}): {(err or out).strip()[-1500:]}")
        if not rows:
            print("    FAIL no assertion rows")
        status = "PASS" if code == 0 and rows and not failed else "FAIL"
        print(f"{status} {name} ({len(rows) - len(failed)}/{len(rows)} assertions)")
        return status


def main() -> int:
    ap = argparse.ArgumentParser(description="sibling DataZooDE extensions' output into anofox_optimize")
    ap.add_argument("extension", help="the built anofox_optimize.duckdb_extension")
    ap.add_argument("files", nargs="*", help=f"the .sql files (default: {os.path.relpath(DEFAULT_DIR, ROOT)}/*.sql)")
    ap.add_argument("--duckdb", help="DuckDB CLI to use (default: download the official one)")
    ap.add_argument("--duckdb-version", default="v1.5.6")
    ap.add_argument("--arch", default="linux_amd64")
    ap.add_argument("--allow-metadata-mismatch", action="store_true",
                    help="SET allow_extensions_metadata_mismatch=true first (local builds: their version is a commit)")
    args = ap.parse_args()

    ext = os.path.abspath(args.extension).replace("\\", "/")
    if not os.path.isfile(ext):
        print(f"Sibling integration FAILED: artifact not found: {ext}")
        return 1
    files = args.files or sorted(glob.glob(os.path.join(DEFAULT_DIR, "*.sql")))
    if not files:
        print(f"Sibling integration FAILED: no .sql files in {DEFAULT_DIR}")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        duckdb = args.duckdb or _download_duckdb_cli(args.duckdb_version, args.arch, tmp)
        home = os.path.join(tmp, "home")
        os.makedirs(home)
        print(f"\nSibling integration\n  optimize : {ext}\n  duckdb   : {duckdb}\n")
        runner = Runner(duckdb, ext, home, args.allow_metadata_mismatch)
        results = {os.path.basename(f): runner.check_file(f) for f in files}
    print("\nSummary")
    for name, status in results.items():
        print(f"  {status:<12} {name}")
    if "FAIL" in results.values():
        print("\nSibling integration FAILED")
        return 1
    print("\nSibling integration PASSED" + (" (with skips)" if "SKIP-NETWORK" in results.values() else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
