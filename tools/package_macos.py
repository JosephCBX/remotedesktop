"""Relocate Lantern and its required media libraries into an Apple Silicon app bundle."""

import argparse
from collections import deque
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


PLUGINS = (
    "app", "applemedia", "audioconvert", "audioresample", "audiotestsrc", "coreelements", "dtls", "nice",
    "opus", "osxaudio", "rsrtp", "rtp", "rtpmanager", "sctp", "srtp", "videoparsersbad",
    "videotestsrc", "webrtc",
)
SYSTEM_PREFIXES = ("/System/Library/", "/usr/lib/")


def run(*argv):
    return subprocess.check_output(argv, text=True)


def dependencies(binary):
    return [line.strip().split(" (compatibility version", 1)[0]
            for line in run("otool", "-L", binary).splitlines()[1:] if line.startswith("\t")]


def rpaths(binary):
    lines = run("otool", "-l", binary).splitlines()
    return [lines[index + 2].strip().removeprefix("path ").split(" (offset ", 1)[0]
            for index, line in enumerate(lines) if line.strip() == "cmd LC_RPATH"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    if args.destination.exists():
        raise FileExistsError(args.destination)
    with tempfile.TemporaryDirectory(dir=args.destination.parent) as staging:
        bundle = Path(staging) / args.destination.name
        package(args.source, bundle)
        bundle.rename(args.destination)


def package(source_app, destination_app):
    gst = Path(run("brew", "--prefix", "gstreamer").strip())
    nice = Path(run("brew", "--prefix", "libnice").strip())
    contents = destination_app / "Contents"
    frameworks = contents / "Frameworks"
    plugins = contents / "PlugIns"
    helpers = contents / "Helpers"
    shutil.copytree(source_app, destination_app, symlinks=True)
    for folder in (frameworks, plugins, helpers):
        folder.mkdir(parents=True)

    executable = contents / "MacOS" / "lantern"
    original = (source_app / "Contents" / "MacOS" / "lantern").resolve()
    pending = deque([(original, executable, False)])
    libraries = {}
    signed_files = []
    bundled_sources = []
    executable_rpaths = rpaths(original)

    def add(source, destination, dylib=False):
        source = source.resolve(strict=True)
        archs = run("lipo", "-archs", source).strip().split()
        if archs == ["arm64"]:
            shutil.copy2(source, destination)
        elif "arm64" in archs:
            run("lipo", source, "-thin", "arm64", "-output", destination)
        else:
            raise ValueError(f"Apple Silicon slice missing in {source}")
        destination.chmod(destination.stat().st_mode | 0o700)
        pending.append((source, destination, dylib))
        signed_files.append(destination)
        bundled_sources.append(source)

    for plugin in PLUGINS:
        name = f"libgst{plugin}.dylib"
        roots = (nice, gst) if plugin == "nice" else (gst,)
        candidates = [root / "lib" / "gstreamer-1.0" / name for root in roots]
        source = next((path for path in candidates if path.is_file()), None)
        if source is None:
            raise FileNotFoundError(f"Required GStreamer plug-in missing: {name}")
        add(source, plugins / name, dylib=True)
    scanner = gst / "libexec" / "gstreamer-1.0" / "gst-plugin-scanner"
    add(scanner, helpers / scanner.name)

    def expand(path, binary):
        return Path(path.replace("@loader_path", str(binary.parent), 1)
                    .replace("@executable_path", str(original.parent), 1))

    while pending:
        source, destination, dylib = pending.popleft()
        source_rpaths = rpaths(source)
        changes = []
        references = dependencies(source)
        if dylib:
            # For a dylib, otool lists its own install ID before the dependencies.
            references = references[1:]
            changes += ["-id", f"@loader_path/{destination.name}"]
        for reference in references:
            if reference.startswith(SYSTEM_PREFIXES):
                continue
            candidates = [expand(reference, source)]
            if reference.startswith("@rpath/"):
                name = reference.removeprefix("@rpath/")
                candidates = [expand(base, source) / name for base in source_rpaths]
                candidates += [expand(base, original) / name for base in executable_rpaths]
                candidates += [gst / "lib" / name, nice / "lib" / name]
            dependency = next((path for path in candidates if path.is_file()), None)
            if dependency is None:
                raise FileNotFoundError(f"Cannot resolve {reference} required by {source}")
            name = dependency.name
            copied = frameworks / name
            real = dependency.resolve()
            if name in libraries and libraries[name] != real:
                raise ValueError(f"Conflicting libraries with the same install name: {name}")
            if name not in libraries:
                libraries[name] = real
                add(real, copied, dylib=True)
            relative = os.path.relpath(copied, destination.parent)
            changes += ["-change", reference, f"@loader_path/{relative}"]
        for rpath in set(rpaths(destination)):
            changes += ["-delete_rpath", rpath]
        if changes:
            run("install_name_tool", *changes, destination)
        relocated = dependencies(destination)[1 if dylib else 0:]
        for reference in relocated:
            if reference.startswith(SYSTEM_PREFIXES):
                continue
            if not reference.startswith("@loader_path/"):
                raise ValueError(f"External dependency in {destination}: {reference}")
            target = expand(reference, destination).resolve(strict=True)
            if not target.is_relative_to(contents.resolve()):
                raise ValueError(f"Dependency points outside the app: {target}")

    resources = contents / "Resources"
    resources.mkdir(exist_ok=True)
    shutil.copy2("LICENSE", resources / "LICENSE.txt")
    shutil.copy2("THIRD_PARTY.md", resources / "THIRD_PARTY.md")
    notices = resources / "ThirdPartyLicenses"
    notices.mkdir()
    brew_cellar = Path(run("brew", "--cellar").strip()).resolve()
    roots = set()
    for library in bundled_sources:
        if library.is_relative_to(brew_cellar):
            formula, version, *_ = library.relative_to(brew_cellar).parts
            roots.add((formula, version))
    for formula, version in sorted(roots):
        root = brew_cellar / formula / version
        for pattern in ("LICENSE*", "COPYING*", "COPYRIGHT*", "NOTICE*"):
            for notice in root.glob(pattern):
                if notice.is_file():
                    shutil.copy2(notice, notices / f"{formula}-{notice.name}")
    (resources / "BundledLibraries.txt").write_text(
        "".join(f"{formula} {version}\n" for formula, version in sorted(roots)), encoding="utf-8")

    for binary in signed_files:
        run("codesign", "--force", "--sign", "-", binary)
    run("codesign", "--force", "--sign", "-", destination_app)
    run("codesign", "--verify", "--deep", "--strict", destination_app)


if __name__ == "__main__":
    main()
