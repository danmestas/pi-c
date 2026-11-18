#!/usr/bin/env python3
"""Local-only evidence parsing tests; no subprocesses or network access."""
import hashlib
import importlib.util
import io
from pathlib import Path
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("remote_collect", ROOT / "tools/remote/collect.py")
collector = importlib.util.module_from_spec(spec)
spec.loader.exec_module(collector)


class CollectionTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.nonce = "0123456789abcdef"
        source = b"int main(void) { return 0; }\n"
        self.sources = (hashlib.sha256(source).hexdigest() + "  test.c\n").encode()
        self.expected = self.root / "sources.sha256"
        self.expected.write_bytes(self.sources)
        self.files = {
            "test.c": source,
            "sources.sha256": self.sources,
            "worker.log": b"payload: noop complete\n",
            "result.txt": b"PASS\n",
            "toolchain-before.txt": b"compiler fingerprint\n",
            "toolchain-after.txt": b"compiler fingerprint\n",
            "supervisor.txt": (
                f"Id=pi-c-s0-{self.nonce}-worker.service\n"
                "ActiveState=active\nSubState=exited\nResult=success\nExecMainStatus=0\n"
            ).encode(),
        }
        for name in (".pi-c-owner", ".upload-complete", ".work-started"):
            self.files[name] = (self.nonce + "\n").encode()

    def archive(self, missing=None, symlink=False):
        files = dict(self.files)
        sums = "".join(hashlib.sha256(body).hexdigest() + "  ./" + name + "\n"
                       for name, body in sorted(files.items()))
        files["SHA256SUMS"] = sums.encode()
        if missing:
            del files[missing]
        path = self.root / "evidence.tar"
        with tarfile.open(path, "w") as tar:
            for name, body in files.items():
                item = tarfile.TarInfo("./" + name)
                item.size = len(body)
                tar.addfile(item, io.BytesIO(body))
            if symlink:
                item = tarfile.TarInfo("./escape")
                item.type = tarfile.SYMTYPE
                item.linkname = "/outside"
                tar.addfile(item)
        return path

    def collect(self, **kwargs):
        return collector.collect(self.archive(**kwargs), self.expected,
                                 self.root / "collected", self.nonce, "noop")

    def test_valid_collection_is_not_qualification_pass_before_teardown(self):
        report = self.collect()
        self.assertEqual(report["status"], "NOT RUN")
        self.assertEqual(report["scope"], "qualification_fixture")
        self.assertEqual(report["worker_result"], "success")
        self.assertTrue(report["collection_verified"])
        self.assertTrue((self.root / "collected/worker.log").is_file())

    def test_changed_toolchain_fails(self):
        self.files["toolchain-after.txt"] = b"changed\n"
        with self.assertRaises(collector.InvalidEvidence):
            self.collect()


    def test_missing_artifact_fails(self):
        with self.assertRaises(collector.InvalidEvidence):
            self.collect(missing="worker.log")

    def test_archive_symlink_fails(self):
        with self.assertRaises(collector.InvalidEvidence):
            self.collect(symlink=True)

    def test_archive_cannot_forge_local_validation_metadata(self):
        for name in ("collection.json", ".collection-verified"):
            self.files[name] = b"forged"
            with self.assertRaisesRegex(collector.InvalidEvidence, "local validation"):
                self.collect()
            del self.files[name]

    def test_forged_source_hash_fails(self):
        self.files["test.c"] = b"modified\n"
        with self.assertRaises(collector.InvalidEvidence):
            self.collect()

    def test_timeout_collected_as_failure_not_success(self):
        self.files.pop("result.txt")
        self.files["supervisor.txt"] = (
            f"Id=pi-c-s0-{self.nonce}-worker.service\n"
            "ActiveState=failed\nSubState=failed\nResult=timeout\nExecMainStatus=15\n"
        ).encode()
        report = self.collect()
        self.assertEqual(report["status"], "FAIL")
        self.assertEqual(report["worker_result"], "timeout")
        self.assertTrue(report["collection_verified"])


    def test_oversized_transport_archive_fails_before_reading(self):
        archive = self.root / "oversized.tar"
        with archive.open("wb") as stream:
            stream.truncate(collector.MAX_BYTES + 1)
        with self.assertRaisesRegex(collector.InvalidEvidence, "transport archive"):
            collector.read_archive(archive)


if __name__ == "__main__":
    unittest.main()
