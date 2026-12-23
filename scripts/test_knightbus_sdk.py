"""Offline regression tests for SDK selection and integrity checks."""
import hashlib
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import zipfile

import knightbus_sdk as sdk


class SdkTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.output = Path(temporary.name) / "build with spaces"
        self.local = Path(temporary.name) / "sdk"
        self.platform = "windows-x64"
        self.library = "lib/knightbus.dll"
        self.manifest = dict(component="sdk", version=sdk.VERSION, target=sdk.PACKAGES[self.platform][0])
        checksums = []
        for name in (*sdk.HEADERS, self.library, "LICENSE", "THIRD-PARTY-NOTICES.txt",
                     "licenses/test/LICENSE", "sources/test.tar"):
            path = self.local / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(name.encode())
            checksums.append(f"{hashlib.sha256(path.read_bytes()).hexdigest()}  {name}")
        (self.local / "SHA256SUMS").write_text("\n".join(checksums))
        (self.local / "release.json").write_text(json.dumps(self.manifest))

    def test_local_override_never_downloads(self):
        with patch.object(sdk.urllib.request, "urlopen") as fetch:
            sdk.prepare(self.output, [self.platform], self.local)
            fetch.assert_not_called()
        for name in (*sdk.HEADERS, self.library):
            self.assertEqual((self.output / name).read_bytes(), (self.local / name).read_bytes())
        self.assertTrue((self.output / "KnightBus/windows-x64/sources/test.tar").is_file())

    def test_wrong_component_or_target_fails_before_staging(self):
        for field in ("component", "target"):
            (self.local / "release.json").write_text(json.dumps({**self.manifest, field: "wrong"}))
            with self.assertRaises(ValueError):
                sdk.prepare(self.output, [self.platform], self.local)
            self.assertFalse((self.output / self.library).exists())

    def test_modified_library_rejected(self):
        (self.local / self.library).write_bytes(b"modified")
        with self.assertRaisesRegex(ValueError, "checksum"):
            sdk.prepare(self.output, [self.platform], self.local)

    def test_download_and_cache_both_require_pinned_hash(self):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as archive:
            for path in self.local.rglob("*"):
                if path.is_file():
                    archive.write(path, path.relative_to(self.local))
        pin = self.manifest["target"], hashlib.sha256(data.getvalue()).hexdigest()
        with patch.dict(sdk.PACKAGES, {self.platform: pin}), \
                patch.object(sdk.urllib.request, "urlopen", return_value=io.BytesIO(data.getvalue())) as fetch:
            sdk.prepare(self.output, [self.platform])
            sdk.prepare(self.output, [self.platform])
            fetch.assert_called_once()
            next((self.output / sdk.VERSION).glob("*.zip")).write_bytes(b"modified")
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                sdk.prepare(self.output, [self.platform])

    def test_bad_download_is_never_cached(self):
        with patch.object(sdk.urllib.request, "urlopen", return_value=io.BytesIO(b"bad")):
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                sdk.prepare(self.output, [self.platform])
        self.assertFalse(list(self.output.rglob("*.zip")))
