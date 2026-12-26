from __future__ import annotations

import os
import pathlib
import subprocess
import tempfile
import unittest

from run_support import git, repository

from moq_trace.run import suite
from moq_trace.run.config import Sync
from moq_trace.run.placement import sync_script


class SyncScriptTests(unittest.TestCase):
    """Run the checkout script against real repositories, as a host's shell would."""

    def setUp(self) -> None:
        self.root = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.wanted = repository(self.root / "wanted", {"lib.txt": "wanted\n"})
        self.unwanted = repository(self.root / "unwanted", {"lib.txt": "unwanted\n"})
        self.origin = repository(self.root / "origin", {"README": "one\n"})
        git(self.origin, "submodule", "--quiet", "add", str(self.wanted), "wanted")
        git(self.origin, "submodule", "--quiet", "add", str(self.unwanted), "unwanted")
        git(self.origin, "commit", "--quiet", "-m", "submodules")

    def _sync(self, checkout: pathlib.Path) -> None:
        sync = Sync(repository=str(self.origin), revision=git(self.origin, "rev-parse", "HEAD"))
        checkout.mkdir(exist_ok=True)
        script = sync_script(sync, ["wanted"])
        environment = {**os.environ, "GIT_CONFIG_COUNT": "1"}
        environment |= {"GIT_CONFIG_KEY_0": "protocol.file.allow", "GIT_CONFIG_VALUE_0": "always"}
        subprocess.run(["sh", "-c", script], cwd=checkout, check=True, capture_output=True, env=environment)

    def test_a_missing_checkout_is_cloned_and_an_existing_one_follows_the_commit(self) -> None:
        checkout = self.root / "host"
        self._sync(checkout)

        self.assertEqual(git(checkout, "rev-parse", "HEAD"), git(self.origin, "rev-parse", "HEAD"))
        self.assertEqual((checkout / "wanted/lib.txt").read_text(), "wanted\n")
        # A submodule no role needs is never fetched.
        self.assertEqual(list((checkout / "unwanted").iterdir()), [])

        (self.origin / "README").write_text("two\n")
        git(self.origin, "commit", "--quiet", "-am", "second")
        self._sync(checkout)

        self.assertEqual((checkout / "README").read_text(), "two\n")

    def test_local_changes_on_the_host_stop_the_checkout(self) -> None:
        checkout = self.root / "host"
        self._sync(checkout)
        (checkout / "README").write_text("edited on the host\n")
        (self.origin / "README").write_text("two\n")
        git(self.origin, "commit", "--quiet", "-am", "second")

        with self.assertRaises(subprocess.CalledProcessError):
            self._sync(checkout)
        self.assertEqual((checkout / "README").read_text(), "edited on the host\n")

    def test_an_edit_the_new_commit_does_not_touch_still_stops_the_run(self) -> None:
        for edited in ("README", "wanted/lib.txt"):
            with self.subTest(edited):
                checkout = self.root / edited.replace("/", "-")
                self._sync(checkout)
                (checkout / edited).write_text("edited on the host\n")
                (self.origin / "other").write_text(f"{edited}\n")
                git(self.origin, "add", "other")
                git(self.origin, "commit", "--quiet", "-m", "elsewhere")

                with self.assertRaises(subprocess.CalledProcessError) as stopped:
                    self._sync(checkout)
                self.assertIn(b"local changes", stopped.exception.stderr)
                self.assertEqual((checkout / edited).read_text(), "edited on the host\n")

    def test_a_submodule_this_run_does_not_use_may_be_behind(self) -> None:
        checkout = self.root / "host"
        self._sync(checkout)
        git(checkout, "-c", "protocol.file.allow=always", "submodule", "update", "--init", "--quiet", "unwanted")
        (self.unwanted / "lib.txt").write_text("newer\n")
        git(self.unwanted, "commit", "--quiet", "-am", "newer")
        git(self.origin, "-c", "protocol.file.allow=always", "submodule", "update", "--init", "--quiet", "unwanted")
        git(self.origin / "unwanted", "pull", "--quiet", "origin", "HEAD")
        git(self.origin, "commit", "--quiet", "-am", "bump unwanted")

        self._sync(checkout)

        self.assertEqual(git(checkout, "rev-parse", "HEAD"), git(self.origin, "rev-parse", "HEAD"))

    def test_a_checkout_left_empty_by_a_failed_fetch_recovers(self) -> None:
        checkout = self.root / "host"
        checkout.mkdir()
        git(checkout, "clone", "--quiet", "--no-checkout", str(self.origin), ".")

        self._sync(checkout)

        self.assertEqual((checkout / "README").read_text(), "one\n")


class RevisionTests(unittest.TestCase):
    """The commit remote hosts are brought to is the controller's HEAD."""

    def test_the_revision_is_head_even_with_uncommitted_changes(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = repository(pathlib.Path(directory) / "suite", {"tracked": "one\n"})
            loaded = suite.Suite(profiles=root, protocol="p", root=root)
            (root / "untracked").write_text("x\n")
            (root / "tracked").write_text("two\n")
            self.assertEqual(suite.revision(loaded), git(root, "rev-parse", "HEAD"))


if __name__ == "__main__":
    unittest.main()
