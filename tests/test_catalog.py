import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from tools import build_manifest_catalog as catalog


class CatalogTests(unittest.TestCase):
    @patch.object(catalog, "http_request")
    def test_corrupt_database_is_replaced_only_with_valid_json(self, request):
        with tempfile.TemporaryDirectory() as directory:
            cache = Path(directory) / "db.json"
            bad = b"!" * 1_000_001
            cache.write_bytes(bad)
            request.return_value = (200, {}, bad + b"!")
            with self.assertRaises(RuntimeError):
                catalog.download_depotkeys_db(cache)
            self.assertEqual(cache.read_bytes(), bad)
            good = b'{"1": {}}' + b" " * 1_000_000
            request.return_value = (200, {}, good)
            self.assertEqual(catalog.download_depotkeys_db(cache), {"1": {}})
            self.assertEqual(cache.read_bytes(), good)

    @patch.object(catalog.time, "sleep")
    @patch.object(catalog, "http_request")
    def test_timeout_retries_then_falls_back(self, request, sleep):
        request.side_effect = [
            TimeoutError(), TimeoutError(),
            (200, {"last-modified": "Wed, 21 Oct 2015 07:28:00 GMT"}, b""),
        ]
        self.assertEqual(catalog.probe_installable("1"), ("1", "revobd", "2015-10-21T07:28:00Z"))
        sleep.assert_called_once()

    @patch.object(catalog, "http_request")
    def test_response_date_is_not_upload_date(self, request):
        request.return_value = (200, {"Date": "Wed, 21 Oct 2015 07:28:00 GMT"}, b"")
        self.assertEqual(catalog.probe_installable("1"), ("1", "mh3", ""))

    @patch.object(catalog, "probe_installable")
    def test_full_refresh_and_incremental_limit(self, probe):
        kwargs = dict(depotkeys={"1": {"title": "New"}, "2": {"title": "Second"}},
                      existing={"1": {"steamAppId": "1", "title": "Old", "hasManifest": True}},
                      hubcap_key="", hubcap_pages=0, workers=1, max_probe=1,
                      steam_dates=False, verbose=False)
        kwargs["existing"]["1"].update(uploadDate="2020-01-01T00:00:00Z", version="2020-01-01")
        probe.return_value = ("1", "mh3", "")
        result = catalog.build_catalog(**kwargs, incremental=False)
        probe.assert_called_once_with("1")
        self.assertEqual(result["entries"][0]["title"], "New")
        self.assertEqual(result["entries"][0]["version"], "2020-01-01")
        probe.reset_mock()
        probe.return_value = ("", "", "")
        result = catalog.build_catalog(**kwargs, incremental=True)
        probe.assert_called_once_with("2")
        self.assertEqual(result["entries"][0]["title"], "Old")
