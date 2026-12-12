"""Run selected worker tests with the Python and application from a release ZIP."""

import argparse
from hashlib import file_digest
import json
from pathlib import Path, PurePosixPath
import shutil
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile

from bootstrap import release_setup


_RUNTIME_PARENT = PurePosixPath("SilverFish/Binaries/Win64/ue4ss/Mods/SilverfishCoopEmbeddedRuntime")
_SHIM_NAME = "_silverfish_snapshot_compare_v1.pyd"
_RUN = """
from pathlib import Path
import sys
import unittest

from tools.silverfish import gameplay_snapshot, service

repo = Path(sys.argv.pop(1))
revision = sys.argv.pop(1)
shim = sys.argv.pop(1) == 'yes'
runtime = Path(sys.executable).parent
if not Path(service.__file__).is_relative_to(runtime / 'app'):
    raise RuntimeError('Imported the workspace instead of the packaged worker')
if shim and gameplay_snapshot._native_copy_frame is None:
    raise RuntimeError('The optional native snapshot test shim did not load')
print(f'Packaged worker {revision}: {service.__file__}', flush=True)
sys.path.extend([str(repo), str(repo / 'tests')])
unittest.main(module=None)
"""


def unpack_runtime(archive: ZipFile, destination: Path, revision: str) -> None:
    interpreters = [release_setup.release_name(member.filename) for member in archive.infolist()
                    if member.filename.endswith("/python.exe")]
    if len(interpreters) != 1 or interpreters[0].parent.parent != _RUNTIME_PARENT:
        raise ValueError("The ZIP does not have a single portable packaged worker")
    runtime = interpreters[0].parent
    names, total = set(), 0
    for member in archive.infolist():
        path = release_setup.release_name(member.filename)
        if not path.is_relative_to(runtime):
            continue
        name = path.relative_to(runtime).as_posix()
        total += member.file_size
        if (name.casefold() in names or len(names) >= release_setup.ENTRY_LIMIT
                or member.file_size > release_setup.FILE_LIMIT or total > release_setup.TOTAL_LIMIT):
            raise ValueError("Conflicting or oversized runtime payload")
        names.add(name.casefold())
        target = destination / name
        target.parent.mkdir(parents=True, exist_ok=True)
        with archive.open(member) as source, target.open("xb") as output:
            shutil.copyfileobj(source, output)
    manifest = json.loads((destination / "runtime-manifest.json").read_bytes())
    if manifest.get("app_revision") != revision:
        raise ValueError("The packaged worker manifest names a different source revision")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--sha256", required=True, help="Expected checksum reported by the packager")
    parser.add_argument("--revision", required=True, help="Full source commit reported by the packager")
    parser.add_argument("--snapshot-test-shim", type=Path,
                        help="Separate offline test extension built from tests/fixtures/native_snapshot_compare_module.cpp")
    parser.add_argument("tests", nargs="+", help="unittest module, class, or test names")
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[1]
    if not release_setup.REVISION.fullmatch(args.revision):
        parser.error("Supply the full lowercase release revision")
    with args.archive.open("rb") as source:
        if file_digest(source, "sha256").hexdigest() != args.sha256:
            parser.error("The archive differs from the recorded release checksum")
        source.seek(0)
        with TemporaryDirectory(prefix="silverfish-packaged-worker-") as temporary:
            runtime = Path(temporary)
            with ZipFile(source) as archive:
                unpack_runtime(archive, runtime, args.revision)
            if args.snapshot_test_shim is not None:
                shutil.copyfile(args.snapshot_test_shim, runtime / _SHIM_NAME)
            result = subprocess.run([str(runtime / "python.exe"), "-B", "-c", _RUN, str(repo), args.revision,
                                     "yes" if args.snapshot_test_shim else "no", *args.tests], cwd=runtime)
    raise SystemExit(result.returncode)


if __name__ == "__main__":
    main()
