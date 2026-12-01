#!/usr/bin/env python3
#
#  Generate a build matrix for use with github workflows
#

from copy import deepcopy
import json
import os
import re
import subprocess
import yaml

docker_run_checks = "src/test/docker/docker-run-checks.sh"

default_args = (
    "--prefix=/usr"
    " --sysconfdir=/etc"
    " --with-systemdsystemunitdir=/etc/systemd/system"
    " --localstatedir=/var"
    " --with-flux-security"
)

DOCKER_REPO = "fluxrm/flux-core"


def on_master_or_tag(matrix):
    return matrix.branch == "master" or matrix.tag


DEFAULT_MULTIARCH_PLATFORMS = {
    "linux/arm64": {
        "when": on_master_or_tag,
        "suffix": " - arm64",
        "command_args": "--install-only ",
        "runner": "ubuntu-24.04-arm",
    },
    "linux/amd64": {"when": lambda _: True, "runner": "ubuntu-latest"},
}


class BuildMatrix:
    def __init__(self):
        self.matrix = []
        self.branch = None
        self.tag = None
        self.rebuild_distros = set()

        #  Set self.branch or self.tag based on GITHUB_REF
        if "GITHUB_REF" in os.environ:
            self.ref = os.environ["GITHUB_REF"]
            match = re.search("^refs/heads/(.*)", self.ref)
            if match:
                self.branch = match.group(1)
            match = re.search("^refs/tags/(.*)", self.ref)
            if match:
                self.tag = match.group(1)

        # Determine which distros need rebuilding based on changed files
        self._detect_rebuild_distros()

    def _detect_rebuild_distros(self):
        """
        Detect which distros need rebuilding using git diff and
        src/test/docker/testenv-affected-distros.sh. Uses the same logic as
        docker-run-checks.sh: diff against the last merge commit.
        """
        self.rebuild_all = False

        try:
            # Get the last merge commit. On master, this is the most recent
            # PR that was merged. On a PR branch, this is where it diverged
            # from master (assuming master uses merge commits).
            result = subprocess.run(
                ["git", "log", "--merges", "-n1", "--format=%H", "HEAD"],
                capture_output=True,
                text=True,
                check=True,
            )
            last_merge = result.stdout.strip()

            if not last_merge:
                # No merge commits found, assume no rebuilds needed
                self.rebuild_distros = set()
                return

            # Get changed files since the last merge
            result = subprocess.run(
                ["git", "diff", "--name-only", last_merge, "HEAD"],
                capture_output=True,
                text=True,
                check=True,
            )
            changed_files = result.stdout

            # Pass changed files to testenv-affected-distros.sh
            result = subprocess.run(
                ["src/test/docker/testenv-affected-distros.sh"],
                input=changed_files,
                capture_output=True,
                text=True,
                check=True,
            )
            self.rebuild_distros = (
                set(result.stdout.strip().split("\n"))
                if result.stdout.strip()
                else set()
            )
        except subprocess.CalledProcessError:
            # If git commands fail, assume no rebuilds needed
            self.rebuild_distros = set()

    def create_docker_tag(self, image, env, command, platform):
        """Create docker tag string if this is master branch or a tag"""
        if self.branch == "master" or self.tag:
            tag = f"{DOCKER_REPO}:{image}"
            if self.tag:
                tag += f"-{self.tag}"
            if platform is not None:
                tag += "-" + platform.split("/")[1]
            env["DOCKER_TAG"] = tag
            command += f" --tag={tag}"
            return True, command

        return False, command

    def add_build(
        self,
        name=None,
        image=None,
        args=default_args,
        jobs=6,
        env=None,
        docker_tag=False,
        coverage=False,
        coverage_flags=None,
        recheck=True,
        platform=None,
        command_args="",
        timeout_minutes=None,
        runner="ubuntu-latest",
    ):
        """Add a build to the matrix.include array"""

        # Extra environment to add to this command:
        # NOTE: ensure we copy the dict rather than modify, re-used dicts can cause
        #       overwriting
        env = dict(env) if env is not None else {}

        # Determine timeout based on build type and whether distro needs rebuilding
        if timeout_minutes is None:
            if coverage:
                timeout_minutes = 45
            elif self.rebuild_all or image in self.rebuild_distros:
                timeout_minutes = 90
            else:
                timeout_minutes = 30

        # hwloc tries to look for opengl devices  by connecting to a port that might
        # sometimes be an x11 port, but more often for us is munge, turn it off
        env["HWLOC_COMPONENTS"] = "-gl"
        # the psm3 connector added to libfabrics in ~1.12 causes errors when allowed to
        # use non-local connectors on a system with virtual NICs, since we're in a
        # docker container, prevent this
        env["PSM3_HAL"] = "loopback"

        if platform:
            command_args += f"--platform={platform}"

        # The command to run:
        command = f"{docker_run_checks} -j{jobs} --image={image} {command_args}"

        # Add --recheck option if requested
        if recheck and "DISTCHECK" not in env:
            command += " --recheck"

        if docker_tag:
            #  Only export docker_tag if this is main branch or a tag:
            docker_tag, command = self.create_docker_tag(image, env, command, platform)

        if coverage:
            env["COVERAGE"] = "t"

        create_release = False
        if self.tag and "DISTCHECK" in env:
            create_release = True

        command += f" -- --enable-docs {args}"

        self.matrix.append(
            {
                "name": name,
                "env": env,
                "command": command,
                "image": image,
                "runner": runner,
                "tag": self.tag,
                "branch": self.branch,
                "coverage": coverage,
                "coverage_flags": coverage_flags,
                "docker_tag": docker_tag,
                "create_release": create_release,
                "timeout_minutes": timeout_minutes,
            }
        )

    def add_multiarch_build(
        self,
        name: str,
        platforms=DEFAULT_MULTIARCH_PLATFORMS,
        default_suffix="",
        image=None,
        docker_tag=True,
        **kwargs,
    ):
        for p, args in platforms.items():
            if args["when"](self):
                suffix = args.get("suffix", default_suffix)
                # add timeout_minutes to kwargs only if in args. This
                # avoids overriding the add_build() default timeout with
                # None if timeout not explicitly set
                if "timeout_minutes" in args:
                    kwargs["timeout_minutes"] = args["timeout_minutes"]
                self.add_build(
                    name + suffix,
                    platform=p,
                    docker_tag=docker_tag,
                    image=image if image is not None else name,
                    command_args=args.get("command_args", ""),
                    runner=args["runner"],
                    **kwargs,
                )

    def check_codecov_config(self, path):
        """
        Ensure after_n_builds in the codecov config at path equals the
        number of coverage builds, so codecov reports only after all
        coverage builds have uploaded.
        """
        expected = sum(1 for build in self.matrix if build["coverage"])
        with open(path) as f:
            conf = yaml.safe_load(f)
        found = {
            "codecov.notify": conf.get("codecov", {})
            .get("notify", {})
            .get("after_n_builds"),
            "comment": conf.get("comment", {}).get("after_n_builds"),
        }
        for key, n in found.items():
            if n != expected:
                raise SystemExit(
                    f"{path}: {key}.after_n_builds is {n}, expected {expected}"
                )

    def __str__(self):
        """Return compact JSON representation of matrix"""
        return json.dumps(
            {"include": self.matrix}, skipkeys=True, separators=(",", ":")
        )


matrix = BuildMatrix()

# Multi-arch builds, arm only builds on
bookworm_platforms = deepcopy(DEFAULT_MULTIARCH_PLATFORMS)
bookworm_platforms["linux/386"] = {
    "when": lambda _: True,
    "suffix": " - 32 bit",
    "runner": "ubuntu-24.04",
}
common_args = (
    "--prefix=/usr"
    " --sysconfdir=/etc"
    " --with-systemdsystemunitdir=/etc/systemd/system"
    " --localstatedir=/var"
    " --with-flux-security"
)
matrix.add_multiarch_build(
    name="bookworm",
    default_suffix=" - test-install",
    platforms=bookworm_platforms,
    args=common_args,
    env=dict(
        TEST_INSTALL="t",
    ),
)

matrix.add_multiarch_build(
    name="noble",
    default_suffix=" - test-install",
    args=common_args,
    env=dict(
        TEST_INSTALL="t",
    ),
)
matrix.add_multiarch_build(
    name="el9",
    default_suffix=" - test-install",
    args=common_args,
    env=dict(
        TEST_INSTALL="t",
    ),
)
matrix.add_multiarch_build(
    name="el10",
    default_suffix=" - test-install",
    args=common_args,
    env=dict(
        TEST_INSTALL="t",
    ),
)
matrix.add_multiarch_build(
    name="alpine",
    default_suffix=" - test-install",
    args=common_args,
    env=dict(
        TEST_INSTALL="t",
    ),
)
matrix.add_multiarch_build(
    name="fedora40",
    default_suffix=" - test-install",
    args=common_args,
    env=dict(
        TEST_INSTALL="t",
    ),
)
# single arch builds that still produce a container
# Ubuntu: TEST_INSTALL
matrix.add_build(
    name="jammy - test-install",
    image="jammy",
    env=dict(
        TEST_INSTALL="t",
    ),
    args="--with-flux-security",
    docker_tag=True,
)

# Ubuntu 20.04: py3.8, deprecated
matrix.add_build(
    name="focal - py3.8",
    image="focal",
    env=dict(PYTHON_VERSION="3.8"),
    docker_tag=True,
)


# Debian: gcc-12, distcheck
matrix.add_build(
    name="bookworm - gcc-12,distcheck",
    image="bookworm",
    env=dict(
        CC="gcc-12",
        CXX="g++12",
        DISTCHECK="t",
    ),
    args="--with-flux-security",
)

# fedora40: clang-18
matrix.add_build(
    name="fedora40 - clang-18",
    image="fedora40",
    env=dict(
        CC="clang-18",
        CXX="clang++-18",
        CFLAGS="-O2 -gdwarf-4",
        chain_lint="t",
        CHECK_LEAKS="t",
    ),
    args="--with-flux-security",
    command_args="--workdir=/usr/src/" + "workdir/" * 15,
)

# coverage, split into shards to reduce wallclock time. Codecov merges
# the reports, see after_n_builds in codecov.yml.
COVERAGE_SHARDS = 2
for i in range(1, COVERAGE_SHARDS + 1):
    matrix.add_build(
        name=f"coverage ({i}/{COVERAGE_SHARDS})",
        image="bookworm",
        coverage_flags="ci-basic",
        coverage=True,
        command_args=f"--shard={i}/{COVERAGE_SHARDS}",
        args="--with-flux-security",
    )

# RHEL8 clone
matrix.add_build(
    name="el8 - ascii",
    image="el8",
    env=dict(PYTHON_VERSION="3.6", LDFLAGS="-Wl,-z,relro  -Wl,-z,now"),
    args="--enable-broken-locale-mode",
)

# el8 - test install
matrix.add_build(
    name="el8 - test-install",
    image="el8",
    env=dict(
        TEST_INSTALL="t",
    ),
    args=common_args,
    docker_tag=True,
)

# RHEL8 clone, system, coverage
matrix.add_build(
    name="el8 - system,coverage",
    coverage_flags="ci-system",
    image="el8",
    coverage=True,
    command_args="--system",
    args="--with-flux-security",
)

# inception
matrix.add_build(
    name="inception",
    image="fedora40",
    command_args="--inception",
)

matrix.check_codecov_config("codecov.yml")

print(matrix)
