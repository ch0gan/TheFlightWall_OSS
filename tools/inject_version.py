"""
Stamp the build with its version: the number in firmware/VERSION, plus the git
revision for builds that are not releases.

Wired into platformio.ini as an extra_script. The device compares FW_VERSION
against the version in the GitHub release manifest to decide whether an update
exists.

A local build is marked `-dirty` when the tree has uncommitted changes. An
image built from an unrecorded state should say so: the point of the version
is answering "what is actually running out there", and "some edit of 2e05f4d"
is a different answer from "2e05f4d".
"""
import os
import subprocess

Import("env")  # noqa: F821  (injected by PlatformIO)


def git(*args):
    try:
        return subprocess.check_output(["git", *args], stderr=subprocess.DEVNULL).decode().strip()
    except Exception:
        return ""


# The release number lives in firmware/VERSION, as MAJOR.MINOR.PATCH. The wall
# compares it with the number in the GitHub release manifest to decide whether
# an update exists, so it has to be a number, not a git hash.
#
# A release build (the GitHub workflow sets FW_RELEASE_BUILD=1) is stamped with
# exactly that number. Any other build adds the git revision after a "+", for
# example "1.0.0+6a2e838-dirty". The wall ignores everything after the "+" when
# comparing, so a local build of 1.0.0 is not offered the 1.0.0 release, and
# the Status card still shows which commit is actually running.
project_dir = env.subst("$PROJECT_DIR")  # noqa: F821
try:
    with open(os.path.join(project_dir, "VERSION")) as f:
        base = f.read().strip()
except OSError:
    base = "0.0.0"

rev = git("rev-parse", "--short", "HEAD") or "unknown"
if rev != "unknown" and git("status", "--porcelain") != "":
    rev += "-dirty"

if os.environ.get("FW_RELEASE_BUILD") == "1":
    version = base
else:
    version = f"{base}+{rev}"

env.Append(CPPDEFINES=[("FW_VERSION", env.StringifyMacro(version))])  # noqa: F821

# Also written BESIDE the binary, and that file -- not git -- is what
# tools/sign_firmware.sh and the release workflow publish as the version.
#
# Deriving the version again at signing time is a bug that hides well: sign an
# existing binary after any further edit and the manifest advertises a version
# the image does not contain. The device then installs it, boots reporting the
# version actually compiled in, sees a different one still on offer, and
# offers the same update forever.
build_dir = env.subst("$BUILD_DIR")  # noqa: F821
os.makedirs(build_dir, exist_ok=True)
with open(os.path.join(build_dir, "fw_version.txt"), "w") as f:
    f.write(version)

print(f"[version] FW_VERSION={version}")
