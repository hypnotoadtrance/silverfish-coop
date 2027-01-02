"""Read the official release index without changing the installed mod."""

from dataclasses import dataclass
from datetime import datetime, timezone
from http.client import HTTPException
import json
import os
import re
import ssl
from urllib.request import HTTPRedirectHandler, HTTPSHandler, Request, build_opener


_REPOSITORY = "hypnotoadtrance/silverfish-coop"
_API = "https://api.github.com/repos/" + _REPOSITORY
_PAGE = "https://github.com/" + _REPOSITORY + "/releases/"
_REVISION = re.compile(r"[0-9a-f]{40}")
_RC_TAG = re.compile(r"v[0-9]{8}\.[0-9]{1,6}\.[0-9]+-rc\.g([0-9a-f]{7})")
_STABLE_TAG = re.compile(r"v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)")
_RESPONSE_LIMIT = 1024 * 1024


def _stable_version(value):
    # Match the installed manifest's 64-character version limit.
    if isinstance(value, str) and len(value) <= 64 and (match := _STABLE_TAG.fullmatch(value)):
        return tuple(map(int, match.groups()))
    return None


def supported_install(revision, version):
    return (isinstance(revision, str) and _REVISION.fullmatch(revision) is not None
            and (version == f"rc-{revision[:7]}" or _stable_version(version) is not None))


@dataclass(frozen=True, slots=True)
class ReleaseUpdate:
    tag: str

    @property
    def version(self):
        match = _RC_TAG.fullmatch(self.tag)
        return "rc-" + match[1] if match else self.tag

    def open(self):
        os.startfile(_PAGE + "tag/" + self.tag)


class _NoRedirects(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def _read(path):
    import certifi

    context = ssl.create_default_context(cafile=certifi.where())
    opener = build_opener(HTTPSHandler(context=context), _NoRedirects())
    request = Request(_API + path, headers={
        "Accept": "application/vnd.github+json",
        "User-Agent": "SilverfishCoop-ReleaseCheck",
        "X-GitHub-Api-Version": "2022-11-28",
    })
    with opener.open(request, timeout=4) as response:
        data = response.read(_RESPONSE_LIMIT + 1)
    if len(data) > _RESPONSE_LIMIT:
        raise ValueError("Release response exceeded its size limit")
    return json.loads(data)


def _published_release(row):
    if not isinstance(row, dict) or row.get("draft") is not False:
        return None
    tag, revision, stamp, assets = (row.get(key) for key in ("tag_name", "target_commitish", "published_at", "assets"))
    if not isinstance(tag, str) or not isinstance(revision, str) or not _REVISION.fullmatch(revision):
        return None
    if match := _RC_TAG.fullmatch(tag):
        if row.get("prerelease", True) is not True or not revision.startswith(match[1]):
            return None
        archive = f"Silverfish-Coop-RC-{match[1]}.zip"
    elif row.get("prerelease") is False and _stable_version(tag) is not None:
        archive = f"Silverfish-Coop-{tag}.zip"
    else:
        return None
    if not isinstance(stamp, str) or not isinstance(assets, list):
        return None
    try:
        published = datetime.fromisoformat(stamp)
    except ValueError:
        return None
    if published.tzinfo is None or published > datetime.now(timezone.utc):
        return None
    if not any(isinstance(asset, dict) and asset.get("name") == archive and asset.get("state") == "uploaded"
               and type(asset.get("size")) is int and asset["size"] > 0
               and asset.get("browser_download_url") == _PAGE + "download/" + tag + "/" + archive for asset in assets):
        return None
    return published, tag, revision


def check(revision, version=None):
    if version is None and isinstance(revision, str):
        version = f"rc-{revision[:7]}"
    if not supported_install(revision, version):
        return None
    try:
        current = _stable_version(version)
        if current is not None:
            # Stable users only follow the latest official release, even if
            # an entire page of candidates has been published since then.
            latest = _published_release(_read("/releases/latest"))
            available = _stable_version(latest[1]) if latest else None
            if available is None or available <= current:
                return None
        else:
            rows = _read("/releases?per_page=30")
            if not isinstance(rows, list):
                return None
            latest = max(filter(None, map(_published_release, rows)), default=None)
        if not latest or latest[2] == revision:
            return None
        _, tag, target = latest
        # The first page also includes file patches, which this check does not use.
        comparison = _read(f"/compare/{revision}...{target}?per_page=1&page=2")
        if isinstance(comparison, dict) and comparison.get("status") == "ahead":
            return ReleaseUpdate(tag)
    except (HTTPException, ImportError, OSError, ValueError):
        return None
    return None
