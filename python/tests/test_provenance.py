from __future__ import annotations

import hashlib
import json
import pathlib
import subprocess
import tempfile
import unittest
from unittest import mock

from pydantic import ValidationError
from run_support import FakeRemote, command_set, git, placement_for, repository

from moq_trace.run import capture, experiment, placement, provenance
from moq_trace.run.config import ExperimentConfig, HostConfig, Hosts, Sync
from moq_trace.run.ssh import SshPool

COMMIT = "a" * 40


class WorkspaceTests(unittest.TestCase):
    """Read the state of real repositories."""

    def setUp(self) -> None:
        self.root = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        library = repository(self.root / "library", {"lib.txt": "one\n"})
        self.workspace = repository(self.root / "workspace", {"README": "one\n"})
        for name in ("deps/used", "deps/absent"):
            git(self.workspace, "submodule", "--quiet", "add", str(library), name)
        git(self.workspace, "commit", "--quiet", "-m", "submodules")
        git(self.workspace, "submodule", "--quiet", "deinit", "deps/absent")
        self.pin = git(library, "rev-parse", "HEAD")

    def _read(self) -> provenance.Workspace:
        state = provenance.read_workspace(self.workspace / "deps")
        self.assertIsNotNone(state)
        self.assertEqual(state.commit, git(self.workspace, "rev-parse", "HEAD"))
        return state

    def test_a_clean_workspace_is_its_commit_and_its_submodules_commits(self) -> None:
        state = self._read()

        self.assertEqual((state.diff, state.untracked), ((), ()))
        self.assertEqual(
            {submodule.path: (submodule.commit, submodule.checked_out) for submodule in state.submodules},
            {"deps/used": (self.pin, True), "deps/absent": (self.pin, False)},
        )

    def test_the_diff_rebuilds_a_dirty_workspace_and_its_submodules(self) -> None:
        used = self.workspace / "deps/used"
        # A commit the pin does not have yet, a staged edit, and unstaged ones.
        (used / "lib.txt").write_text("two\n")
        git(used, "commit", "--quiet", "-am", "unpinned")
        (used / "lib.txt").write_text("three\r\n")
        (self.workspace / "README").write_text("two\n")
        git(self.workspace, "add", "README")
        (self.workspace / "new").write_text("x\n")
        (used / "new").write_text("x\n")
        state = self._read()

        self.assertEqual(state.untracked, ("new", "deps/used/new"))
        commits = {submodule.path: submodule.commit for submodule in state.submodules}
        self.assertEqual(commits["deps/used"], git(used, "rev-parse", "HEAD"))
        self.assertNotEqual(commits["deps/used"], self.pin)

        rebuilt = self.root / "rebuilt"
        (rebuilt / "deps/used").mkdir(parents=True)
        (rebuilt / "README").write_text("one\n")
        (rebuilt / "deps/used/lib.txt").write_text("one\n")
        patch = "".join(f"{line}\n" for line in state.diff).encode()
        subprocess.run(["git", "apply"], cwd=rebuilt, input=patch, check=True, capture_output=True)
        self.assertEqual((rebuilt / "README").read_bytes(), b"two\n")
        self.assertEqual((rebuilt / "deps/used/lib.txt").read_bytes(), b"three\r\n")

    def test_a_directory_outside_git_has_no_workspace_state(self) -> None:
        with self.assertLogs(provenance._log, "WARNING"):
            self.assertIsNone(provenance.read_workspace(self.root))


class RecordTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self) -> None:
        self.root = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.enterContext(mock.patch.object(placement, "RemoteHost", FakeRemote))

    def _config(self, **overrides) -> ExperimentConfig:
        fields = {"output": self.root / "run", "relay_args": (), "protocol": "moq-transport-16"}
        return ExperimentConfig(**{**fields, **overrides})

    def _synced(self, relay: dict | None = None, sync: dict | None = None, **overrides) -> ExperimentConfig:
        """A remote relay that this run synchronizes and builds."""

        host = {"ssh": "me@relay", "checkout": "/ws/relays/alpha", **(relay or {})}
        commit = {"repository": "https://example.com/ws.git", "revision": COMMIT, "relay_root": "/ws"}
        commit |= {"relay_submodules": ("relays/alpha",), **(sync or {})}
        fields = {"relay_bin": "/ws/relays/alpha/target/relay", "relay_build": "make", **overrides}
        return self._config(hosts=Hosts(relay=HostConfig(**host)), sync=Sync(**commit), **fields)

    async def _record(self, config: ExperimentConfig, relay: tuple[str, ...] = ("relay",)) -> dict:
        config.output.mkdir(exist_ok=True)
        with self.assertLogs(provenance._log, "WARNING"):
            await provenance.write_record(config, placement_for(config), command_set(relay=relay), self.root)
        text = (config.output / provenance.RUN_RECORD).read_text()
        provenance.RunRecord.model_validate_json(text)
        return json.loads(text)

    async def test_a_relay_this_run_synchronized_and_built_has_its_revision(self) -> None:
        launched = {
            "directly": ({}, ("relay",)),
            "through a launcher": (
                {"relay_bin": "/caps/setpriv"},
                ("/caps/setpriv", "--", "/ws/relays/alpha/target/relay"),
            ),
        }
        for how, (overrides, command) in launched.items():
            with self.subTest(how):
                relay = (await self._record(self._synced(**overrides), command))["binaries"]["relay"]
                self.assertEqual(relay["path"], "me@relay:/ws/relays/alpha/target/relay")
                self.assertEqual((relay["revision"], relay["revision_unknown"]), (COMMIT, None))

    async def test_a_binary_this_run_did_not_build_has_an_unknown_revision(self) -> None:
        launcher = ("/caps/setpriv", "--", "/home/me/patched/relay")
        cases = {
            "local": (self._config(), ("relay",), "existing local binary"),
            "no sync": (self._synced().model_copy(update={"sync": None}), ("relay",), "did not synchronize"),
            "own checkout": (self._synced(sync={"relay_root": None}), ("relay",), "did not synchronize"),
            "own submodule": (self._synced(sync={"relay_submodules": ()}), ("relay",), "did not synchronize"),
            "no build": (self._synced(relay={"build": ""}), ("relay",), "skipped the build"),
            "own build": (self._synced(relay={"build": "cp /tmp/relay ."}), ("relay",), "replaced the build command"),
            "own binary": (self._synced(relay_bin="/home/me/patched/relay"), ("relay",), "outside the checkout"),
            "launched binary": (self._synced(), launcher, "outside the checkout"),
        }
        for case, (config, command, reason) in cases.items():
            with self.subTest(case):
                relay = (await self._record(config, command))["binaries"]["relay"]
                self.assertIsNone(relay["revision"])
                self.assertIn(reason, relay["revision_unknown"])

    async def test_secrets_stay_out_of_the_settings(self) -> None:
        config = self._synced(
            relay={"env": {"MOQ_TRACE_SUDO_PASSWORD": "s3cret", "LTTNG_HOME": "/tmp/lttng"}},
            sync={"repository": "https://me:s3cret@example.com/ws.git"},
            relay_env={"API_TOKEN": "s3cret", "RUST_LOG": "info"},
        )
        record = await self._record(config)

        self.assertNotIn("s3cret", json.dumps(record))
        self.assertEqual(record["settings"]["relay_env"], {"API_TOKEN": "<redacted>", "RUST_LOG": "info"})
        self.assertEqual(record["settings"]["hosts"]["relay"]["env"]["LTTNG_HOME"], "/tmp/lttng")
        self.assertEqual(record["settings"]["sync"]["repository"], "https://<redacted>@example.com/ws.git")
        # The run itself still gets them.
        self.assertEqual(config.relay_env["API_TOKEN"], "s3cret")

    async def test_another_schema_version_is_rejected(self) -> None:
        record = await self._record(self._config())
        with self.assertRaisesRegex(ValidationError, "schema_version"):
            provenance.RunRecord.model_validate_json(json.dumps({**record, "schema_version": 2}))

    async def test_an_untraced_local_run_leaves_its_record(self) -> None:
        workspace = repository(self.root / "workspace", {"README": "one\n"})
        binary = self.root / "relay"
        binary.write_text("relay\n")
        config = self._config(
            relay_bin=binary,
            trace=False,
            monitor_resources=False,
            monitor_goodput=False,
            warmup_seconds=0,
            duration_seconds=0.1,
            cooldown_seconds=0,
            object_size=999,
        )
        with (
            mock.patch.object(experiment, "commands", return_value=command_set()),
            mock.patch.object(capture, "set_socket_buffers", autospec=True),
            mock.patch.object(capture, "socket_buffers", autospec=True, return_value={}),
        ):
            output = await experiment.run(config, SshPool(), workspace)

        record = json.loads((output / "run.json").read_text())
        self.assertEqual(record["workspace"]["commit"], git(workspace, "rev-parse", "HEAD"))
        self.assertEqual(record["settings"]["object_size"], 999)
        self.assertEqual(record["binaries"]["relay"]["sha256"], hashlib.sha256(b"relay\n").hexdigest())


if __name__ == "__main__":
    unittest.main()
