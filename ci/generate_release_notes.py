#!/usr/bin/env python3
"""Generate clean, structured GitHub Release notes from tag annotations,
commit history, and optional SHA256SUMS.txt for TCL NXTPAPER 11 Kernel releases.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

CATEGORIES: list[tuple[str, re.Pattern[str]]] = [
    (
        "Bug Fixes",
        re.compile(r"^fix(?:\((?P<scope>[^)]+)\))?!?:\s*", re.I),
    ),
    (
        "Performance & Memory",
        re.compile(
            r"^(?:perf(?:\((?P<scope>[^)]+)\))?"
            r"|(?P<subsys>mm(?:/[^\s:(]+)?|vmalloc)(?:\((?P<subscope>[^)]+)\))?)"
            r"!?:\s*",
            re.I,
        ),
    ),
    (
        "Features & Subsystems",
        re.compile(r"^feat(?:\((?P<scope>[^)]+)\))?!?:\s*", re.I),
    ),
    (
        "Kernel Configuration",
        re.compile(r"^(?:config|defconfig)(?:\((?P<scope>[^)]+)\))?!?:\s*", re.I),
    ),
    (
        "Build & CI",
        re.compile(r"^(?:ci|build)(?:\((?P<scope>[^)]+)\))?!?:\s*", re.I),
    ),
]

EXCLUDE_PATTERNS: list[re.Pattern[str]] = [
    re.compile(r"^(?:chore|docs|style|test|wip)(?:\([^)]*\))?!?:\s*", re.I),
    re.compile(r"^Merge\s+(?:pull request|branch|remote-tracking branch)\b", re.I),
]

OTHER_TITLE = "Other Changes"

TITLE_PREFIX_RE = re.compile(
    r"^TCL\s+NXTPAPER\s+11\s+Kernel(?:\s+v?[^\s(]+)?\s*",
    re.I,
)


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


def resolve_repo_dir(repo_dir: str) -> str | None:
    if repo_dir:
        return repo_dir
    if git("rev-parse", "--is-inside-work-tree", check=False) == "true":
        return None
    script_repo = str(Path(__file__).resolve().parent.parent)
    if git("rev-parse", "--is-inside-work-tree", cwd=script_repo, check=False) == "true":
        return script_repo
    return None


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
    return git(
        "for-each-ref",
        "--format=%(contents)",
        f"refs/tags/{tag}",
        cwd=cwd,
        check=False,
    )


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


def format_commit_subject(subject: str, match: re.Match[str] | None) -> str:
    if not match:
        return subject
    body = subject[match.end():].strip()
    if not body:
        return subject

    gd = match.groupdict()
    subsys = (gd.get("subsys") or "").strip()
    scope = (gd.get("scope") or gd.get("subscope") or "").strip()

    if subsys and scope:
        label = f"{subsys}({scope})"
    elif subsys:
        label = subsys
    elif scope:
        label = scope
    else:
        label = ""

    return f"**{label}:** {body}" if label else body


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
            m = pat.match(subject)
            if m:
                buckets[title].append((sha, format_commit_subject(subject, m)))
                matched = True
                break
        if not matched:
            buckets[OTHER_TITLE].append((sha, subject))

    # Avoid an empty changelog if a release only contained excluded commits
    if not any(buckets.values()) and skipped:
        buckets[OTHER_TITLE].extend(skipped)

    return {k: v for k, v in buckets.items() if v}


def strip_outer_parens(text: str) -> str:
    s = text.strip()
    if len(s) >= 2 and s[0] == "(" and s[-1] == ")":
        depth = 0
        for idx, ch in enumerate(s):
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0 and idx != len(s) - 1:
                    return s
        if depth == 0:
            return s[1:-1].strip()
    return s


def format_highlights(annotation: str) -> list[str]:
    raw_lines = [line.rstrip() for line in annotation.strip().splitlines()]
    while raw_lines and not raw_lines[0].strip():
        raw_lines.pop(0)
    while raw_lines and not raw_lines[-1].strip():
        raw_lines.pop()

    if not raw_lines:
        return []

    first = raw_lines[0].strip()
    rest = raw_lines[1:]
    while rest and not rest[0].strip():
        rest.pop(0)

    # Single-line legacy tag message (e.g. v1.0 ~ v1.4)
    if not rest:
        cleaned = strip_outer_parens(TITLE_PREFIX_RE.sub("", first, count=1))
        summary = cleaned if cleaned else first
        return [summary]

    # Multi-line annotated tag (e.g. v1.5 with summary + bullet list)
    out: list[str] = []
    if TITLE_PREFIX_RE.match(first):
        cleaned = strip_outer_parens(TITLE_PREFIX_RE.sub("", first, count=1))
        if cleaned:
            out.append(cleaned)
            out.append("")
    else:
        out.append(first)
        if rest and not rest[0].lstrip().startswith(("-", "*")):
            out.append("")

    out.extend(rest)
    return out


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
        "## Build Artifacts & SHA-256",
        "",
        "| File | Size | SHA-256 |",
        "| --- | --- | --- |",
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
    highlights = format_highlights(annotation)
    if highlights:
        lines.append("## Highlights")
        lines.append("")
        lines.extend(highlights)
        lines.append("")

    commits = get_commits(prev_tag, tag, cwd=cwd)
    grouped = classify_commits(commits)

    lines.append("## Changelog")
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
    elif not prev_tag:
        lines.append(f"- Initial release (`{tag}`).")
        lines.append("")
    else:
        lines.append(f"- No new commits since `{prev_tag}`.")
        lines.append("")

    lines.append("---")
    lines.append("")

    if sha_file:
        lines.extend(build_sha_table(sha_file, asset_dir))

    lines.extend(
        [
            "## Compatibility & Flashing",
            "",
            "- **Target & ABI:** TCL NXTPAPER 11 (MT8788 / ARMv8.0-A); preserves 12,285 baseline ABI symbols for stock vendor `.ko` modules.",
            f"- **Flashing:** `fastboot flash boot nxtpaper11-boot-{tag}-stock.img`",
            "- **APatch Root:** Patch the stock `boot.img` locally in the APatch app on-device (`CONFIG_KALLSYMS_ALL=y` and lock-safe `CONFIG_REKERNEL=y` built in).",
            "",
        ]
    )

    if include_compare and repo:
        if prev_tag:
            lines.append(
                f"**Full Changelog:** https://github.com/{repo}/compare/{prev_tag}...{tag}"
            )
        else:
            lines.append(
                f"**Full Changelog:** https://github.com/{repo}/commits/{tag}"
            )
        lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate GitHub Release notes")
    parser.add_argument("--tag", required=True, help="Target git tag (e.g. v1.4)")
    parser.add_argument(
        "--prev-tag",
        default="",
        help="Override previous tag (auto-detected if omitted)",
    )
    parser.add_argument(
        "--repo",
        default=os.environ.get("GITHUB_REPOSITORY", ""),
        help="GitHub owner/repo",
    )
    parser.add_argument("--sha256-file", default="", help="Path to SHA256SUMS.txt")
    parser.add_argument(
        "--asset-dir",
        default="",
        help="Directory containing release assets for file sizes",
    )
    parser.add_argument(
        "--repo-dir",
        default="",
        help="Git repository directory (defaults to CWD or script repo)",
    )
    parser.add_argument(
        "--include-compare",
        action="store_true",
        help="Include Full Changelog compare URL at the bottom",
    )
    parser.add_argument(
        "-o",
        "--output",
        default="",
        help="Write output markdown to file (stdout if omitted)",
    )
    args = parser.parse_args()

    cwd = resolve_repo_dir(args.repo_dir)
    repo = args.repo or detect_github_repo(cwd=cwd)
    prev_tag = args.prev_tag or find_prev_tag(args.tag, cwd=cwd)
    sha_path = Path(args.sha256_file) if args.sha256_file else None
    asset_dir = (
        Path(args.asset_dir)
        if args.asset_dir
        else (sha_path.parent if sha_path else None)
    )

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
