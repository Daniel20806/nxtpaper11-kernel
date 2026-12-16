#!/usr/bin/env python3
"""Generate structured GitHub Release notes from tag annotations, commit history,
and optional SHA256SUMS.txt for TCL NXTPAPER 11 Kernel releases.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

CATEGORIES: list[tuple[str, re.Pattern[str]]] = [
    ("✨ Features & Subsystems", re.compile(r"^feat(?:\([^)]*\))?!?:\s*", re.I)),
    ("⚡ Performance", re.compile(r"^perf(?:\([^)]*\))?!?:\s*", re.I)),
    ("🧠 Memory Management (mm/vmalloc)", re.compile(r"^(?:mm(?:/[^\s:]+)?|vmalloc)(?:\([^)]*\))?!?:\s*", re.I)),
    ("🐛 Bug Fixes & Hardware Stability", re.compile(r"^fix(?:\([^)]*\))?!?:\s*", re.I)),
    ("⚙️ Kernel Config & Networking", re.compile(r"^(?:config|defconfig)(?:\([^)]*\))?!?:\s*", re.I)),
    ("🔧 CI & Build System", re.compile(r"^(?:ci|build)(?:\([^)]*\))?!?:\s*", re.I)),
]

EXCLUDE_PATTERNS: list[re.Pattern[str]] = [
    re.compile(r"^(?:chore|docs|style|test|wip)(?:\([^)]*\))?!?:\s*", re.I),
    re.compile(r"^Merge\s+(?:pull request|branch|remote-tracking branch)\b", re.I),
]

OTHER_TITLE = "📝 Other Changes"


def git(*args: str, cwd: str | None = None, check: bool = True) -> str:
    res = subprocess.run(
        ["git", *args],
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if check and res.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)} failed: {res.stderr.strip()}")
    return res.stdout.strip()


def detect_github_repo(cwd: str | None = None) -> str:
    url = git("remote", "get-url", "origin", cwd=cwd, check=False)
    m = re.search(r"github\.com[:/]([^/\s]+/[^/\s]+?)(?:\.git)?$", url)
    return m.group(1) if m else ""


def find_prev_tag(tag: str, cwd: str | None = None) -> str:
    return git(
        "describe",
        "--tags",
        "--abbrev=0",
        "--match",
        "v*",
        f"{tag}^",
        cwd=cwd,
        check=False,
    )


def get_tag_annotation(tag: str, cwd: str | None = None) -> str:
    obj_type = git("cat-file", "-t", f"refs/tags/{tag}", cwd=cwd, check=False)
    if obj_type != "tag":
        return ""
    return git("for-each-ref", "--format=%(contents)", f"refs/tags/{tag}", cwd=cwd, check=False)


def get_commits(prev_tag: str, tag: str, cwd: str | None = None) -> list[tuple[str, str]]:
    rev_range = f"{prev_tag}..{tag}" if prev_tag else tag
    out = git(
        "log",
        "--no-merges",
        "--format=%h%x1f%s",
        rev_range,
        cwd=cwd,
        check=False,
    )
    commits: list[tuple[str, str]] = []
    for line in out.splitlines():
        if "\x1f" not in line:
            continue
        sha, subject = line.split("\x1f", 1)
        commits.append((sha.strip(), subject.strip()))
    return commits


def classify_commits(
    commits: list[tuple[str, str]],
) -> dict[str, list[tuple[str, str]]]:
    buckets: dict[str, list[tuple[str, str]]] = {title: [] for title, _ in CATEGORIES}
    buckets[OTHER_TITLE] = []
    skipped: list[tuple[str, str]] = []

    for sha, subject in commits:
        if any(pat.match(subject) for pat in EXCLUDE_PATTERNS):
            skipped.append((sha, subject))
            continue

        matched = False
        for title, pat in CATEGORIES:
            if pat.match(subject):
                buckets[title].append((sha, subject))
                matched = True
                break
        if not matched:
            buckets[OTHER_TITLE].append((sha, subject))

    # Avoid an empty changelog if a release only contained excluded commits
    if not any(buckets.values()) and skipped:
        buckets[OTHER_TITLE].extend(skipped)

    return {k: v for k, v in buckets.items() if v}


def format_size(path: Path) -> str:
    if not path.is_file():
        return "-"
    size = path.stat().st_size
    if size >= 1024 * 1024:
        return f"{size / (1024 * 1024):.2f} MiB ({size:,} B)"
    if size >= 1024:
        return f"{size / 1024:.1f} KiB ({size:,} B)"
    return f"{size} B"


def build_sha_table(sha_file: Path, asset_dir: Path | None) -> list[str]:
    if not sha_file.is_file():
        return []
    rows: list[str] = []
    for raw in sha_file.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split(None, 1)
        if len(parts) != 2:
            continue
        digest, fname = parts[0], parts[1].lstrip("*")
        size_str = format_size(asset_dir / fname) if asset_dir else "-"
        rows.append(f"| `{fname}` | {size_str} | `{digest}` |")
    if not rows:
        return []
    return [
        "## 📦 Artifacts & SHA-256 Checksums",
        "",
        "| File | Size | SHA-256 |",
        "|---|---|---|",
        *rows,
        "",
    ]


def build_notes(
    tag: str,
    prev_tag: str,
    repo: str,
    sha_file: Path | None,
    asset_dir: Path | None,
    include_compare: bool,
    cwd: str | None = None,
) -> str:
    lines: list[str] = []

    annotation = get_tag_annotation(tag, cwd=cwd)
    if annotation:
        lines.append("## 📋 Release Summary")
        lines.append("")
        for a_line in annotation.splitlines():
            lines.append(f"> {a_line}" if a_line.strip() else ">")
        lines.append("")

    commits = get_commits(prev_tag, tag, cwd=cwd)
    grouped = classify_commits(commits)

    range_label = f"`{prev_tag}..{tag}`" if prev_tag else f"`{tag}`"
    lines.append(f"## 🔄 Changes ({range_label})")
    lines.append("")

    if grouped:
        for title, items in grouped.items():
            lines.append(f"### {title}")
            for sha, subject in items:
                if repo:
                    ref = f"[`{sha}`](https://github.com/{repo}/commit/{sha})"
                else:
                    ref = f"`{sha}`"
                lines.append(f"- {subject} ({ref})")
            lines.append("")
    else:
        lines.append("- No new commits since previous tag.")
        lines.append("")

    if sha_file:
        lines.extend(build_sha_table(sha_file, asset_dir))

    lines.extend(
        [
            "## 🛠️ Flashing / Root Notes",
            "",
            "- **Stock boot image**: flash via `fastboot flash boot nxtpaper11-boot-"
            f"{tag}-stock.img`.",
            "- **APatch Root**: patch the stock `boot.img` directly in the APatch app on-device "
            "(`CONFIG_KALLSYMS_ALL=y` and lock-safe `CONFIG_REKERNEL=y` are built in).",
            "",
        ]
    )

    if include_compare and prev_tag and repo:
        lines.append(
            f"**Full Changelog**: https://github.com/{repo}/compare/{prev_tag}...{tag}"
        )
        lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate GitHub Release notes")
    parser.add_argument("--tag", required=True, help="Target git tag (e.g. v1.4)")
    parser.add_argument("--prev-tag", default="", help="Override previous tag (auto-detected if omitted)")
    parser.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", ""), help="GitHub owner/repo")
    parser.add_argument("--sha256-file", default="", help="Path to SHA256SUMS.txt")
    parser.add_argument("--asset-dir", default="", help="Directory containing release assets for file sizes")
    parser.add_argument("--repo-dir", default="", help="Git repository directory (defaults to CWD)")
    parser.add_argument(
        "--include-compare",
        action="store_true",
        help="Include Full Changelog compare URL (use when not pairing with GitHub generate_release_notes)",
    )
    parser.add_argument("-o", "--output", default="", help="Write output markdown to file (stdout if omitted)")
    args = parser.parse_args()

    cwd = args.repo_dir or None
    repo = args.repo or detect_github_repo(cwd=cwd)
    prev_tag = args.prev_tag or find_prev_tag(args.tag, cwd=cwd)
    sha_path = Path(args.sha256_file) if args.sha256_file else None
    asset_dir = Path(args.asset_dir) if args.asset_dir else (sha_path.parent if sha_path else None)

    notes = build_notes(
        tag=args.tag,
        prev_tag=prev_tag,
        repo=repo,
        sha_file=sha_path,
        asset_dir=asset_dir,
        include_compare=args.include_compare,
        cwd=cwd,
    )

    if args.output:
        Path(args.output).write_text(notes, encoding="utf-8")
    else:
        sys.stdout.write(notes)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
