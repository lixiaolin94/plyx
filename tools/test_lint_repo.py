#!/usr/bin/env python3
"""
tools/test_lint_repo.py — Dual-State Verification Proof for tools/lint_repo.py.

State 1: Runs lint_repo.py against the clean repository -> MUST pass 12/12 (exit 0).
State 2: Creates 12 isolated temp-dir copies of the tracked repository and injects
         exactly 1 synthetic violation per rule -> MUST fail (exit 1) and report
         the exact expected rule ID for all 12/12 rules!
"""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
LINT_SCRIPT = REPO_ROOT / "tools" / "lint_repo.py"

SKIP_COPY_DIRS = {
    ".git",
    ".gradle",
    "__pycache__",
    "build",
    "third_party",
    "local_notes",
    "backups",
}


def copy_clean_tree(src: Path, dst: Path) -> None:
    def _ignore(directory: str, names: list[str]) -> set[str]:
        rel = Path(directory).relative_to(src).as_posix()
        ignored: set[str] = set()
        for n in names:
            if n in SKIP_COPY_DIRS or n in {".cxx", ".DS_Store", ".env.local", "local.properties"}:
                ignored.add(n)
            elif n.endswith((".pyc", ".pyo", ".local.ini")):
                ignored.add(n)
            elif rel == "android" and n == "build":
                ignored.add(n)
            elif rel == "android/app" and n == "build":
                ignored.add(n)
        return ignored

    shutil.copytree(src, dst, ignore=_ignore)


def run_linter(target_root: Path) -> tuple[int, dict]:
    proc = subprocess.run(
        [sys.executable, str(LINT_SCRIPT), "--root", str(target_root), "--json"],
        capture_output=True,
        text=True,
    )
    data = json.loads(proc.stdout)
    return proc.returncode, data


def mut_unknown_sources(r: Path) -> None:
    p = r / "README.md"
    p.write_text(p.read_text(encoding="utf-8") + "\nOpen \u672a\u77e5\u6765\u6e90 tab.\n", encoding="utf-8")


def mut_legacy_ids(r: Path) -> None:
    p = r / "README.md"
    p.write_text(p.read_text(encoding="utf-8") + "\nLegacy package: org.hlvr." + "pico\n", encoding="utf-8")


def mut_personal_paths(r: Path) -> None:
    p = r / "runtime/platform/build.sh"
    p.write_text(p.read_text(encoding="utf-8") + "\n# /Users/" + "alice/secret\n", encoding="utf-8")


def mut_git_hard_dep(r: Path) -> None:
    p = r / "runtime/platform/build.sh"
    p.write_text(p.read_text(encoding="utf-8") + "\nSHA=$(git rev-parse HEAD)\n", encoding="utf-8")


def mut_manifest_gradle_sync(r: Path) -> None:
    p = r / "VERSION"
    txt = p.read_text(encoding="utf-8")
    p.write_text(txt.replace("VERSION_NAME=0.0.1-beta.1", "VERSION_NAME=0.0.1-beta.99"), encoding="utf-8")


def mut_icon_sync(r: Path) -> None:
    p = r / "android/icon_artwork/layer_0_background.png"
    p.write_bytes(b"not-a-valid-png")


def mut_adb_safety(r: Path) -> None:
    p = r / "README.md"
    p.write_text(p.read_text(encoding="utf-8") + "\n```bash\nadb install -r build/dist/PLyx-0.0.1-beta.1-release.apk\n```\n", encoding="utf-8")


def mut_md_links(r: Path) -> None:
    p = r / "README.md"
    p.write_text(p.read_text(encoding="utf-8") + "\nSee [broken](docs/DOES_NOT_EXIST.md).\n", encoding="utf-8")


def mut_script_syntax(r: Path) -> None:
    p = r / "runtime/platform/build.sh"
    p.write_text(p.read_text(encoding="utf-8") + "\nif [ 1 = 1 ; then\n", encoding="utf-8")


def mut_build_gates(r: Path) -> None:
    p = r / "android/build_apk.sh"
    txt = p.read_text(encoding="utf-8")
    p.write_text(txt.replace("verify_apk_provenance.py", "skipped_provenance_check.py"), encoding="utf-8")


def mut_preset_invariants(r: Path) -> None:
    p = r / "android/scripts/run_plyx.sh"
    txt = p.read_text(encoding="utf-8")
    p.write_text(txt.replace('_FDM_DEF_FRAG="2"', '_FDM_DEF_FRAG="4"'), encoding="utf-8")


def mut_tracked_artifacts(r: Path) -> None:
    (r / "runtime/turnip/turnip_verification.json").write_text('{"stale": true}\n', encoding="utf-8")


def mut_foreign_non_readme(r: Path) -> None:
    p = r / "docs/ARCHITECTURE.md"
    tok = "Qua" + "lyx"
    p.write_text(p.read_text(encoding="utf-8") + f"\nRef: {tok}\n", encoding="utf-8")


def mut_bilingual_crosslink(r: Path) -> None:
    p = r / "README.md"
    p.write_text(p.read_text(encoding="utf-8").replace("(README-CN.md)", "(MISSING.md)"), encoding="utf-8")


def mut_svg_text_fallback(r: Path) -> None:
    p = r / "docs/assets/plyx-banner.svg"
    p.write_text(p.read_text(encoding="utf-8").replace("</svg>", "<text>fallback</text></svg>"), encoding="utf-8")


def mut_stale_preset_doc(r: Path) -> None:
    p = r / "docs/ROADMAP.md"
    p.write_text(p.read_text(encoding="utf-8") + "\nLegacy default: 1656x1536.\n", encoding="utf-8")


NEGATIVE_FIXTURES = [
    ("no_unknown_sources_guidance", mut_unknown_sources),
    ("no_legacy_ids_or_foreign_markers", mut_legacy_ids),
    ("no_legacy_ids_or_foreign_markers", mut_foreign_non_readme),
    ("no_personal_paths_or_device_ids", mut_personal_paths),
    ("no_git_hard_dependency", mut_git_hard_dep),
    ("manifest_gradle_buildscript_sync", mut_manifest_gradle_sync),
    ("icon_artwork_and_res_sync", mut_icon_sync),
    ("adb_safety_guards", mut_adb_safety),
    ("markdown_links_and_paths_valid", mut_md_links),
    ("markdown_links_and_paths_valid", mut_bilingual_crosslink),
    ("markdown_links_and_paths_valid", mut_svg_text_fallback),
    ("script_syntax_and_py_compile", mut_script_syntax),
    ("build_apk_gates_wired", mut_build_gates),
    ("run_plyx_preset_invariants", mut_preset_invariants),
    ("run_plyx_preset_invariants", mut_stale_preset_doc),
    ("no_tracked_build_or_json_artifacts", mut_tracked_artifacts),
]


def main() -> int:
    print("=== Dual-State Proof for tools/lint_repo.py ===")
    rc1, rep1 = run_linter(REPO_ROOT)
    print(f"[State 1 — Clean Repo] rc={rc1} passed={rep1['passed_rules']}/{rep1['total_rules']}")
    if rc1 != 0 or not rep1["pass"]:
        print("FAIL: Clean repo did not pass 12/12!", file=sys.stderr)
        for rule_id in rep1["failed_rules"]:
            print(f"  FAIL {rule_id}: {rep1['results'][rule_id]['errors'][:3]}", file=sys.stderr)
        return 1

    caught = 0
    with tempfile.TemporaryDirectory(prefix="plyx_lint_test_") as td:
        base_copy = Path(td) / "base"
        copy_clean_tree(REPO_ROOT, base_copy)
        for idx, (rule_id, mutator) in enumerate(NEGATIVE_FIXTURES, 1):
            fix_dir = Path(td) / f"fix_{idx:02d}_{rule_id}"
            shutil.copytree(base_copy, fix_dir)
            mutator(fix_dir)
            rc, rep = run_linter(fix_dir)
            ok = (rc == 1) and (rule_id in rep["failed_rules"])
            tag = "CAUGHT" if ok else "MISSED"
            print(f"  [{tag}] {rule_id} ({mutator.__name__}, rc={rc}, failed_rules={rep['failed_rules']})")
            if ok:
                caught += 1

    print(f"[State 2 — Negative Fixtures] caught={caught}/{len(NEGATIVE_FIXTURES)}")
    if caught != len(NEGATIVE_FIXTURES):
        print("FAIL: Not all negative fixtures were caught!", file=sys.stderr)
        return 1

    print(f"DUAL-STATE PROOF PASS: {rep1['passed_rules']}/{rep1['total_rules']} clean + {caught}/{len(NEGATIVE_FIXTURES)} negative fixtures caught!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
