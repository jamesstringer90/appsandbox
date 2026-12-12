#!/usr/bin/env python3
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
import xml.etree.ElementTree as ET
import zipfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
INPUTS = json.loads((HERE / "build-inputs.json").read_text())
BINARIES = ("asb_umd12.so", "libdxcompiler.so", "libdxcore.so")
WDK_HEADERS = """LsaLookup.h basetsd.h concurrencysal.h d3d10TokenizedProgramFormat.hpp
d3d10umddi.h d3d11TokenizedProgramFormat.hpp d3d12TokenizedProgramFormat.hpp
d3d12umddi.h d3d9types.h d3dkmddi.h d3dkmdt.h d3dkmthk.h d3dukmdt.h d3dumddi.h
driverspecs.h dxgi.h dxgicommon.h dxgiddi.h dxgiformat.h dxgitype.h dxmini.h
dxva.h guiddef.h no_sal2.h ntdef.h ntstatus.h poppack.h pshpack1.h pshpack2.h
pshpack4.h pshpack8.h rpcsal.h sal.h sdkddkver.h sdv_driverspecs.h specstrings.h
specstrings_strict.h specstrings_undef.h winerror.h""".split()


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def project_sources(project):
    return [node.attrib["Include"].replace("\\", "/")
            for node in ET.parse(HERE / project).iter(
                "{http://schemas.microsoft.com/developer/msbuild/2003}ClCompile")
            if "Include" in node.attrib]


def sources():
    result = project_sources("asb_umd12.vcxproj")
    if len({Path(name).name for name in result}) != len(result):
        raise ValueError("Duplicate driver source basename")
    for name in result:
        if not (HERE / name).is_file():
            raise ValueError(f"Missing GPU driver source: {name}")
    return result


def source_identity():
    files = {HERE / name for name in sources()}
    files.update((HERE / "linux-dxcore.cpp", HERE / "linux-dxg.patch",
                  HERE.parent / "linux/asb_drm/asb_drm_uapi.h"))
    files.update(p for p in HERE.iterdir() if p.is_file() and
                 (p.suffix in (".h", ".inc", ".vcxproj", ".json", ".py") or p.name == "Makefile"))
    for directory in (HERE.parent / "transport", HERE.parent / "ivshmem",
                      ROOT / "vendor/microsoft-DirectX-Headers/include",
                      ROOT / "vendor/microsoft-gdeflate"):
        files.update(p for p in directory.rglob("*") if p.is_file() and
                     p.suffix in (".c", ".cpp", ".h", ".hpp", ".inc", ".hlsl", ".idl"))
    digest = hashlib.sha256()
    for path in sorted({p.resolve() for p in files}):
        digest.update(path.relative_to(ROOT).as_posix().encode() + b"\0")
        digest.update(bytes.fromhex(sha256(path)))
    return digest.hexdigest()


def fetch_archive(cache, name, expected, url):
    path = cache / name
    if path.is_file() and sha256(path) == expected:
        return path
    with tempfile.NamedTemporaryFile(dir=cache, delete=False) as partial:
        temporary = Path(partial.name)
    try:
        subprocess.run(["curl", "--fail", "--location", "--retry", "2", "--silent",
                        "--show-error", "--proto", "=https", "--proto-redir", "=https",
                        "--output", str(temporary), url], check=True)
        if sha256(temporary) != expected:
            raise ValueError(f"SHA256 mismatch for {name}")
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)
    return path


def fetch_package(package, cache):
    name = f"{package['Id']}.{package['Version']}.nupkg"
    url = f"https://api.nuget.org/v3-flatcontainer/{package['Id']}/{package['Version']}/{name}"
    return fetch_archive(cache, name, package["Hash"].lower(), url)


def restore_dxg(cache, directory):
    source = INPUTS["linuxDxg"]
    revision = source["revision"]
    cache.mkdir(parents=True, exist_ok=True)
    archive = fetch_archive(cache, f"libdxg-{revision}.tar.gz", source["sha256"],
                            f"{source['repository']}/{revision}")
    with tarfile.open(archive) as src:
        for name in ("src/d3dkmt-wsl.cpp", "include/dxg/d3dkmthk.h", "include/dxg/d3dkmdt.h",
                     "include/dxg/d3dukmdt.h", "LICENSE"):
            path = directory / name
            path.parent.mkdir(parents=True, exist_ok=True)
            data = src.extractfile(f"libdxg-{revision}/{name}").read()
            path.write_bytes(data.replace(b"\r\n", b"\n"))
    subprocess.run(["patch", "-s", "-p1", "-i", str(HERE / "linux-dxg.patch")],
                   cwd=directory, check=True)


def header_identity():
    return [p["Hash"].lower() for p in INPUTS["headerPackages"]]


def verify_headers(directory):
    details = json.loads((directory / ".packages.json").read_text())
    if details["packages"] != header_identity() or set(details["headers"]) != set(WDK_HEADERS):
        raise ValueError("Linux WDK headers do not match the pinned build inputs")
    for name, digest in details["headers"].items():
        if sha256(directory / name) != digest:
            raise ValueError(f"Linux WDK header changed: {name}")


def restore_headers(cache, directory):
    try:
        verify_headers(directory)
        return
    except (OSError, ValueError, KeyError):
        pass
    cache.mkdir(parents=True, exist_ok=True)
    directory.mkdir(parents=True, exist_ok=True)
    wanted = {name.casefold(): name for name in WDK_HEADERS}
    found = {}
    for package in INPUTS["headerPackages"]:
        with zipfile.ZipFile(fetch_package(package, cache)) as archive:
            for entry in archive.infolist():
                if entry.is_dir() or not entry.filename.startswith(package["Prefix"]):
                    continue
                relative = entry.filename.removeprefix(package["Prefix"])
                parts = relative.split("/")
                if len(parts) != 2 or parts[0] not in ("um", "shared"):
                    continue
                name = wanted.get(parts[1].casefold())
                if name:
                    content = archive.read(entry)
                    if name in found and found[name] != content:
                        raise ValueError(f"Conflicting WDK header: {name}")
                    found[name] = content
    if found.keys() != set(WDK_HEADERS):
        raise ValueError(f"Missing WDK headers: {sorted(set(WDK_HEADERS) - found.keys())}")
    for name, content in found.items():
        (directory / name).write_bytes(content)
    details = {"packages": header_identity(), "headers": {name: sha256(directory / name) for name in WDK_HEADERS}}
    (directory / ".packages.json").write_text(json.dumps(details, indent=2) + "\n")
    verify_headers(directory)


def binary_hashes(driver):
    result = {}
    for name in BINARIES:
        path = driver / name
        with path.open("rb") as stream:
            header = stream.read(64)
        if len(header) < 64 or header[:6] != b"\x7fELF\x02\x01" or header[16:20] != b"\x03\x00\xb7\x00":
            raise ValueError(f"Invalid ARM64 ELF shared library: {name}")
        result[name] = sha256(path)
    return result


def write_payload(driver, headers, dxc_source):
    verify_headers(headers)
    revision = subprocess.check_output(["git", "-C", str(dxc_source), "rev-parse", "HEAD"], text=True).strip()
    if revision != INPUTS["linuxDxc"]["revision"]:
        raise ValueError("DXC source does not match the pinned revision")
    payload = {"version": 1, "sourceSha256": source_identity(), "wdkPackages": header_identity(),
               "dxcRevision": revision, "binaries": binary_hashes(driver)}
    (driver / "source-version.json").write_text(json.dumps(payload, indent=2) + "\n")


def verify_payload(driver):
    data = json.loads((driver / "source-version.json").read_text())
    expected = {"version": 1, "sourceSha256": source_identity(), "wdkPackages": header_identity(),
                "dxcRevision": INPUTS["linuxDxc"]["revision"], "binaries": binary_hashes(driver)}
    if data != expected:
        raise ValueError("Linux GPU driver payload is stale or does not match the pinned source and build inputs")


def main():
    parser = argparse.ArgumentParser()
    command = parser.add_subparsers(dest="command", required=True)
    command.add_parser("sources")
    command.add_parser("dxc-repository")
    command.add_parser("dxc-revision")
    dxg = command.add_parser("restore-dxg")
    dxg.add_argument("cache", type=Path)
    dxg.add_argument("directory", type=Path)
    restore = command.add_parser("restore-headers")
    restore.add_argument("cache", type=Path)
    restore.add_argument("headers", type=Path)
    stamp = command.add_parser("stamp")
    stamp.add_argument("driver", type=Path)
    stamp.add_argument("headers", type=Path)
    stamp.add_argument("dxc_source", type=Path)
    verify = command.add_parser("verify")
    verify.add_argument("driver", type=Path)
    args = parser.parse_args()
    if args.command == "sources":
        print(" ".join(sources()))
    elif args.command == "dxc-repository":
        print(INPUTS["linuxDxc"]["repository"])
    elif args.command == "dxc-revision":
        print(INPUTS["linuxDxc"]["revision"])
    elif args.command == "restore-dxg":
        restore_dxg(args.cache, args.directory)
    elif args.command == "restore-headers":
        restore_headers(args.cache, args.headers)
    elif args.command == "stamp":
        write_payload(args.driver, args.headers, args.dxc_source)
    else:
        verify_payload(args.driver)


if __name__ == "__main__":
    main()
