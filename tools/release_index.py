"""Build the repository's publication-ordered release and playtest download index."""

import argparse
import json
import re
from pathlib import Path
from time import time_ns
from urllib.parse import quote
from urllib.request import Request, urlopen


REPOSITORY = "hypnotoadtrance/silverfish-coop"
RELEASES = f"https://github.com/{REPOSITORY}/releases"
INDEX = Path(__file__).resolve().parents[1] / "docs" / "RELEASES.md"


def published_releases():
    page = 1
    releases = []
    # The public release list can lag behind a just-published tag.
    refresh = time_ns()
    while True:
        url = f"https://api.github.com/repos/{REPOSITORY}/releases?per_page=100&page={page}&refresh={refresh}"
        request = Request(url, headers={"Accept": "application/vnd.github+json", "User-Agent": "SilverfishCoop-ReleaseIndex"})
        with urlopen(request, timeout=15) as response:
            batch = json.load(response)
        releases.extend(row for row in batch if not row["draft"] and row["published_at"])
        if len(batch) < 100:
            break
        page += 1
    if not releases:
        raise RuntimeError("GitHub returned no published releases")
    return sorted(releases, key=lambda row: (row["published_at"], row["id"]), reverse=True)


def release_asset(row):
    tag = row["tag_name"]
    if row["prerelease"]:
        # Early prereleases used a short rc-<revision> tag.
        match = re.fullmatch(r"(?:v[0-9]{8}\.[0-9]{1,6}\.[0-9]+-rc\.g|rc-)([0-9a-f]{7})", tag)
        if not match:
            return None
        name = f"Silverfish-Coop-RC-{match[1]}.zip"
    else:
        if len(tag) > 64 or not re.fullmatch(r"v(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}", tag):
            return None
        name = f"Silverfish-Coop-{tag}.zip"
    url = f"{RELEASES}/download/{tag}/{name}"
    return next((a for a in row["assets"] if a["name"] == name and a["state"] == "uploaded"
                 and a["size"] > 0 and a["browser_download_url"] == url), None)


def render(releases):
    history, latest = [], {}
    for row in releases:
        tag = row["tag_name"]
        release_notes = f"[{row.get('name') or tag}]({RELEASES}/tag/{quote(tag, safe='')})"
        asset = release_asset(row)
        if asset:
            heading = "Latest test build" if row["prerelease"] else "Latest stable release"
            latest.setdefault(heading, f"[Download {asset['name']}]({asset['browser_download_url']}) \u00b7 {release_notes}")
        published = row["published_at"].replace("T", " ").removesuffix("Z")
        history.append((published, release_notes, asset))

    if not latest:
        raise RuntimeError("No published build with a matching uploaded ZIP")

    lines = ["# Silverfish Co-op downloads", "",
             "Use the same ZIP on every PC. [Installation instructions](../README.md#install-or-update)", ""]
    for heading in ("Latest stable release", "Latest test build"):
        if heading in latest:
            lines.extend([f"## {heading}", "", latest[heading], ""])
    lines.extend(["## Download history", "",
                  "Builds are listed by publication time, newest first. Stable releases are kept. "
                  "For test builds, we keep up to three from today and the newest from each previous day "
                  "using Mountain Time.", "",
                  "| Published (UTC) | Release notes | ZIP |", "| --- | --- | --- |"])
    for published, release_notes, asset in history:
        download = f"[Download]({asset['browser_download_url']})" if asset else "ZIP unavailable"
        lines.append(f"| {published} | {release_notes} | {download} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="Verify the index without writing it")
    args = parser.parse_args()
    contents = render(published_releases())
    if args.check:
        if not INDEX.is_file() or INDEX.read_text(encoding="utf-8") != contents:
            parser.exit(1, "The release index differs from GitHub. Run python tools/release_index.py.\n")
    else:
        INDEX.write_text(contents, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
