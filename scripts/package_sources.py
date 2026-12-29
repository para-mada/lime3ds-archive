"""Archive Lime3DS sources for the Windows installer and check the distribution."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[1]


def source_archive(destination):
    def git_paths(*args):
        listing = subprocess.check_output(["git", "ls-files", "-z", *args], cwd=ROOT)
        return {name for name in listing.split(b"\0") if name}

    paths = ("CMakeLists.txt", "CMakePresets.json", "CMakeModules", "src", "externals",
             "scripts", "dist", "license.txt", "README.md", "EASY_LAUNCH.md", ".gitmodules")
    tracked = git_paths("--recurse-submodules", "--", *paths)
    local = git_paths("--others", "--exclude-standard", "--", "src", "scripts", "dist", "CMakeModules")
    allowed_suffixes = {".cpp", ".h", ".ui", ".ps1", ".py", ".cmd", ".nsi", ".ico", ".cmake"}
    extras = {"src/lime_qa/CMakeLists.txt", "scripts/room/Dockerfile",
              "scripts/room/README.md", "scripts/room/compose.yml"}
    for entry in local:
        name = os.fsdecode(entry)
        if Path(name).suffix.lower() not in allowed_suffixes and name not in extras:
            raise ValueError(f"Review unexpected local source before packaging: {entry!r}")
    # cpp-jwt ships example/test signing keys, including embedded copies in
    # its standalone test programs. None of these are used by the emulator.
    fixtures = (b"externals/cpp-jwt/tests/certs/", b"externals/cpp-jwt/examples/rsa_256/",
                b"externals/cpp-jwt/include/jwt/test/")
    files = sorted(path for path in (tracked | local) if not path.startswith(fixtures)
                   and not path.lower().endswith(b".log"))
    subprocess.run(
        ["tar", "--no-recursion", "-czf", str(destination), "--null", "-T", "-"],
        cwd=ROOT, input=b"\0".join(files) + b"\0", check=True,
    )
    verify_public_sources(destination)


def verify_public_sources(path):
    private_key = re.compile(rb"-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----")
    key_types = {".key", ".pfx", ".p12", ".pk8", ".jks", ".kdbx", ".p8"}
    with tarfile.open(path, "r|gz") as archive:
        for entry in archive:
            if not entry.isfile():
                continue
            name = Path(entry.name)
            if name.suffix.lower() in key_types or (
                name.suffix.lower() == ".pem" and entry.name != "externals/libressl/cert.pem"
            ):
                raise ValueError(f"Unexpected key or certificate file: {name}")
            data = archive.extractfile(entry).read()
            if private_key.search(data):
                raise ValueError(f"Private key marker in {name}")
            if name.suffix.lower() == ".pem" and (
                set(re.findall(rb"-----BEGIN ([A-Z0-9 ]+)-----", data)) != {b"CERTIFICATE"}
            ):
                raise ValueError(f"Unexpected PEM contents: {name}")


if __name__ == "__main__":
    source_archive(Path(sys.argv[1]).resolve())
