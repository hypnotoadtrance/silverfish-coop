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
_SHIMS = {
    "snapshot": "_silverfish_snapshot_compare_v1.pyd",
    "datagram": "_silverfish_game_datagram_v1.pyd",
    "steam": "_silverfish_steam_messages_v1.pyd",
}
_RUN = """
from pathlib import Path
import os
import sys
import unittest

from tools.silverfish import gameplay_snapshot, link, service, steamworks

repo = Path(sys.argv.pop(1))
revision = sys.argv.pop(1)
shims = sys.argv.pop(1).split(',')
sdk = sys.argv.pop(1)
if sdk:
    os.environ['SILVERFISH_TEST_STEAM_DLL'] = sdk
runtime = Path(sys.executable).parent
if not Path(service.__file__).is_relative_to(runtime / 'app'):
    raise RuntimeError('Imported the workspace instead of the packaged worker')
for name, loaded in [('snapshot', gameplay_snapshot._native_copy_frame),
                     ('datagram', link._native_game_datagram), ('steam', steamworks._native_messages)]:
    if name in shims and loaded is None:
        raise RuntimeError(f'The requested {name} test shim did not load')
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
    for name in _SHIMS:
        parser.add_argument(f"--{name}-test-shim", type=Path, help=f"Offline {name} test extension")
    parser.add_argument("--steam-test-sdk", type=Path, help="Offline Steam SDK fixture DLL")
    parser.add_argument("--development-fixtures", action="store_true",
                        help="Also stage the offline report tool, bootstrap and staging inputs for source-only tests")
    parser.add_argument("tests", nargs="+", help="unittest module, class, or test names")
    args = parser.parse_args()
    if bool(args.steam_test_sdk) != bool(args.steam_test_shim):
        parser.error("Provide the Steam shim and its offline SDK fixture together")
    sdk = str(args.steam_test_sdk.resolve(strict=True)) if args.steam_test_sdk else ""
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
            if args.development_fixtures:
                # The embedded interpreter ignores PYTHONPATH, including in the pipe-test
                # subprocess. Never replace the ZIP's worker or ship these inputs.
                print("Adding developer-only inputs to the temporary test directory", flush=True)
                for relative in ("bootstrap/coordinator.py", "tools/compare_network_reports.py"):
                    target = runtime / "app" / relative
                    target.parent.mkdir(exist_ok=True)
                    with (repo / relative).open("rb") as source_file, target.open("xb") as output:
                        shutil.copyfileobj(source_file, output)
                shutil.copytree(repo / "mod/SilverfishCoop", runtime / "app/mod/SilverfishCoop")
            enabled = []
            for name, filename in _SHIMS.items():
                extension = getattr(args, f"{name}_test_shim")
                if extension:
                    shutil.copyfile(extension, runtime / filename)
                    enabled.append(name)
            result = subprocess.run([str(runtime / "python.exe"), "-B", "-c", _RUN, str(repo), args.revision,
                                     ",".join(enabled), sdk, *args.tests], cwd=runtime)
    raise SystemExit(result.returncode)


if __name__ == "__main__":
    main()
