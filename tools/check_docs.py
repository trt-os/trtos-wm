#!/usr/bin/env python3
"""Per-repo docs check. Fails on: dead repo paths in docs, files no doc covers, outdated docs/abi.md (only in the abi repo),
source changed without its doc. --reviewed skips the last check, only after confirming the doc is still accurate.
Identical copy in every trtos repo (tools/check_docs.py); trtos-image's run_tests.sh checks they match."""
import pathlib, re, subprocess, sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
docs = [p for p in [ROOT / "CLAUDE.md", *sorted((ROOT / "docs").glob("*.md"))] if p.exists()]
tops = {p.name for p in ROOT.iterdir() if p.is_dir() and not p.name.startswith(".") and p.name not in ("build", "dist", "repos", "__pycache__")}
errors, covers = [], {}
for doc in docs:
    name, text = doc.relative_to(ROOT).as_posix(), doc.read_text()
    for path in re.findall(r"`([\w.-]+/[\w./-]+)`", text):
        if path.split("/")[0] in tops and not (ROOT / path).exists():
            errors.append(f"{name}: no such path {path}")
    for line in text.splitlines():
        if line.startswith("covers:"):
            for path in re.findall(r"`([^`]+)`", line):
                if not (ROOT / path).exists():
                    errors.append(f"{name}: covers missing file {path}")
                covers[path] = name

def git(*args):
    return subprocess.run(["git", *args], cwd=ROOT, capture_output=True, text=True).stdout.split()

exempt = {"tools/check_docs.py", "tools/hooks/pre-commit", ".gitignore", ".gitmodules", "CLAUDE.md"}
for path in git("ls-files", "--cached", "--others", "--exclude-standard"):
    if (ROOT / path).exists() and path not in covers and path not in exempt and not path.startswith(("docs/", "repos/")):
        errors.append(f"{path}: not covered by any doc")

if (ROOT / "tools/gen_abi.py").exists():
    sys.path.insert(0, str(ROOT / "tools"))
    from gen_abi import generate
    if (ROOT / "docs/abi.md").read_text() != generate()[2]:
        errors.append("docs/abi.md is outdated: run tools/gen_abi.py")

if "--reviewed" not in sys.argv and git("rev-parse", "--verify", "-q", "HEAD"):
    changed = set(git("diff", "--name-only", "HEAD"))
    for path in sorted(changed):
        if path in covers and covers[path] not in changed:
            errors.append(f"{path} changed but {covers[path]} did not (check it, then --reviewed or SKIP_DOC_SYNC=1 git commit)")

print("\n".join(errors) or "docs ok")
sys.exit(bool(errors))
