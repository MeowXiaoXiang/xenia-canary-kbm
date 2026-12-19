"""Check build provenance independently of the xb entry point."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


@unittest.skipUnless(shutil.which("cmake") and shutil.which("git"),
                     "CMake and Git required")
class VersionHeaderTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="xenia-version-test-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.repo = self.root / "repo"
        self.repo.mkdir()
        self.header = self.root / "version.h"
        self.script = Path(__file__).resolve().parents[2] / "cmake" / "XeniaVersion.cmake"
        self.git("init", "-b", "main")
        self.base = self.commit("base")
        self.git("update-ref", "refs/remotes/upstream/canary_experimental", self.base)
        self.head = self.commit("fork")

    def git(self, *args):
        return subprocess.check_output(
            ["git", "-c", "user.name=Version Test", "-c",
             "user.email=version-test@example.invalid", *args],
            cwd=self.repo, stderr=subprocess.STDOUT, text=True).strip()

    def commit(self, text):
        (self.repo / "file.txt").write_text(text, encoding="utf-8")
        self.git("add", "file.txt")
        self.git("commit", "-m", text)
        return self.git("rev-parse", "HEAD")

    def generate(self, source=None, **env):
        build_env = os.environ.copy()
        build_env.pop("GITHUB_EVENT_NAME", None)
        build_env.pop("GITHUB_REF", None)
        build_env.update(env)
        subprocess.run(
            ["cmake", f"-DXE_SOURCE_DIR={source or self.repo}",
             f"-DXE_VERSION_H={self.header}", "-P", str(self.script)],
            check=True, env=build_env, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True)
        return self.header.read_text(encoding="utf-8")

    def test_uses_integrated_ancestor_not_latest_upstream(self):
        self.git("checkout", "-b", "upstream-change", self.base)
        upstream = self.commit("new upstream")
        self.git("update-ref", "refs/remotes/upstream/canary_experimental", upstream)
        self.git("checkout", "main")
        contents = self.generate()
        self.assertIn(f'#define XE_BUILD_COMMIT "{self.head}"', contents)
        self.assertIn(f'#define XE_BUILD_UPSTREAM_COMMIT "{self.base}"', contents)
        self.assertNotIn(upstream, contents)

    def test_refreshes_after_commit_and_leaves_identical_header_untouched(self):
        self.generate()
        os.utime(self.header, (1_000_000_000, 1_000_000_000))
        stamp = self.header.stat().st_mtime_ns
        self.generate()
        self.assertEqual(self.header.stat().st_mtime_ns, stamp)
        new_head = self.commit("next fork")
        self.assertIn(f'#define XE_BUILD_COMMIT "{new_head}"', self.generate())

    def test_detached_and_pull_request_builds(self):
        self.git("checkout", "--detach")
        contents = self.generate(GITHUB_EVENT_NAME="pull_request",
                                 GITHUB_REF="refs/pull/12/merge")
        self.assertIn('#define XE_BUILD_BRANCH "detached"', contents)
        self.assertIn('#define XE_BUILD_PR_NUMBER "12"', contents)

    def test_missing_upstream_ref_is_explicit(self):
        self.git("update-ref", "-d", "refs/remotes/upstream/canary_experimental")
        contents = self.generate()
        self.assertIn(f'#define XE_BUILD_COMMIT "{self.head}"', contents)
        self.assertIn('#define XE_BUILD_UPSTREAM_COMMIT "unknown"', contents)

    def test_source_archive_has_unknown_upstream(self):
        archive = self.root / "archive"
        archive.mkdir()
        contents = self.generate(source=archive)
        self.assertIn('#define XE_BUILD_BRANCH "tarball"', contents)
        self.assertIn('#define XE_BUILD_UPSTREAM_COMMIT "unknown"', contents)


if __name__ == "__main__":
    unittest.main()
