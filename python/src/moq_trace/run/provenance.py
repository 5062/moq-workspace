"""Record what one run measured: its code, its settings, and its binaries.

The runner launches binaries it did not necessarily build, so the record keeps
two things apart: the workspace's state on the controller, which is always
known, and each binary's source revision, which is known only when this run
synchronized the checkout and built the binary there.
"""

from __future__ import annotations

import asyncio
import logging
import pathlib
import re
from typing import Any, Literal

from pydantic import JsonValue

from ..metadata import ArtifactModel, CommandSet
from .config import ExperimentConfig
from .placement import ROLES, Placement
from .suite import git

_log = logging.getLogger(__name__)

# File the runner writes into every run directory.
RUN_RECORD = "run.json"

_SECRET_NAME = re.compile(r"PASSWORD|PASSWD|PASSPHRASE|SECRET|TOKEN|CREDENTIAL|API_?KEY|PRIVATE_?KEY", re.IGNORECASE)
_REDACTED = "<redacted>"


class Submodule(ArtifactModel):
    """One of the workspace's submodules, at its pinned commit when it is not checked out."""

    path: str
    commit: str
    checked_out: bool


class Workspace(ArtifactModel):
    """The controller's workspace when the run started. Without `diff` and `untracked` it was clean."""

    commit: str
    submodules: tuple[Submodule, ...]
    # Paths only: their contents are not saved.
    untracked: tuple[str, ...]
    # The lines of a patch from `commit` and its submodule pins to the working tree.
    diff: tuple[str, ...]


class Binary(ArtifactModel):
    """One role's program, and the workspace commit it was built from when this run built it."""

    path: str
    sha256: str | None
    revision: str | None
    # Why `revision` is null.
    revision_unknown: str | None


class RunRecord(ArtifactModel):
    """Everything needed to tie a run's result to code and settings."""

    schema_version: Literal[1]
    binaries: dict[Literal["relay", "publisher", "subscriber"], Binary]
    # The `ExperimentConfig` the run used: the relay's launch settings and the workload.
    settings: dict[str, JsonValue]
    # `None` when the workspace is not a readable git checkout.
    workspace: Workspace | None


def read_workspace(directory: pathlib.Path) -> Workspace | None:
    """Read the state of the git checkout that holds `directory`."""

    try:
        root = pathlib.Path(git(directory, "rev-parse", "--show-toplevel").removesuffix("\n"))
        submodules = []
        for line in git(root, "submodule", "status").splitlines():
            # `-` marks a submodule that is not checked out; a description may follow the path.
            state, commit, path = re.fullmatch(r"(.)([0-9a-f]+) (.*?)(?: \([^()]*\))?", line).groups()
            submodules.append(Submodule(path=path, commit=commit, checked_out=state != "-"))
        untracked = []
        for path in (".", *(submodule.path for submodule in submodules if submodule.checked_out)):
            listed = git(root / path, "ls-files", "--others", "--exclude-standard", "--directory", "-z")
            untracked += [str(pathlib.PurePath(path, name)) for name in listed.split("\0") if name]
        patch = ("--no-ext-diff", "--no-color", "--binary", "--submodule=diff", "--ignore-submodules=untracked")
        diff = git(root, "diff", *patch, "HEAD").removesuffix("\n")
        return Workspace(
            commit=git(root, "rev-parse", "HEAD").strip(),
            submodules=tuple(submodules),
            untracked=tuple(untracked),
            diff=tuple(diff.split("\n")) if diff else (),
        )
    except ValueError as error:
        _log.warning("the run record has no workspace state: %s", error)
        return None


def _program(placement: Placement, command: CommandSet, role: str) -> str:
    """The path of the program a role runs on its host."""

    if role != "relay":
        return placement.bench_binary(role)
    # A launcher such as setpriv names the relay it starts after `--`.
    if "--" in command.relay[:-1]:
        wrapped = command.relay[command.relay.index("--") + 1]
        if wrapped.startswith("/"):
            return wrapped
    return placement.relay_binary()


def _revision(placement: Placement, role: str, program: str) -> tuple[str | None, str | None]:
    """The commit `program` was built from, or why this run cannot know it.

    Call it after `Placement.sync` and `Placement.build` have succeeded.
    """

    spec, sync = placement.spec(role), placement.config.sync
    if spec is None:
        return None, "the run used an existing local binary"
    root = None if sync is None else sync.relay_root if role == "relay" else spec.checkout
    if root is None or spec.checkout is None:
        return None, "the run did not synchronize the checkout"
    if spec.build is not None:
        return None, f"hosts.{role}.build replaced the build command" if spec.build else "the run skipped the build"
    if not getattr(placement.config, "relay_build" if role == "relay" else "bench_build"):
        return None, "the run skipped the build"
    host = placement.host(role)
    root, checkout = pathlib.PurePosixPath(host.path(root)), pathlib.PurePosixPath(host.path(spec.checkout))
    # Only these submodules were brought to the commit; another may be at any.
    submodules = (*sync.submodules, *(sync.relay_submodules if role == "relay" else ()))
    if checkout != root and not any(checkout.is_relative_to(root / submodule) for submodule in submodules):
        return None, "the run did not synchronize the checkout"
    if ".." in pathlib.PurePosixPath(program).parts or not pathlib.PurePosixPath(program).is_relative_to(checkout):
        return None, "the binary is outside the checkout the run built"
    return sync.revision, None


def _settings(config: ExperimentConfig) -> dict[str, Any]:
    """The run's settings without environment secrets or a login in the repository URL."""

    settings = config.model_dump(mode="json")
    for environment in (settings["relay_env"], *(host["env"] for host in settings["hosts"].values() if host)):
        environment.update({name: _REDACTED for name in environment if _SECRET_NAME.search(name)})
    if settings["sync"] is not None:
        settings["sync"]["repository"] = re.sub(
            r"^(https?://)[^/]*@", rf"\1{_REDACTED}@", settings["sync"]["repository"]
        )
    return settings


async def write_record(
    config: ExperimentConfig, placement: Placement, command: CommandSet, workspace: pathlib.Path
) -> None:
    """Write `run.json`, once the binaries are built and before the relay starts."""

    binaries = {}
    for role in ROLES:
        program, host = _program(placement, command, role), placement.host(role)
        revision, unknown = _revision(placement, role, program)
        binaries[role] = Binary(
            path=host.qualify(program),
            sha256=await host.sha256(program),
            revision=revision,
            revision_unknown=unknown,
        )
    record = RunRecord(
        schema_version=1,
        binaries=binaries,
        settings=_settings(config),
        workspace=await asyncio.to_thread(read_workspace, workspace),
    )
    (placement.output / RUN_RECORD).write_text(record.model_dump_json(indent=2) + "\n")
