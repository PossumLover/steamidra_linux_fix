import unittest
from unittest.mock import patch

from tools import build_manifest_catalog as catalog


class CatalogTests(unittest.TestCase):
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
        probe.return_value = ("1", "mh3", "")
        result = catalog.build_catalog(**kwargs, incremental=False)
        probe.assert_called_once_with("1")
        self.assertEqual(result["entries"][0]["title"], "New")
        probe.reset_mock()
        probe.return_value = ("", "", "")
        result = catalog.build_catalog(**kwargs, incremental=True)
        probe.assert_called_once_with("2")
        self.assertEqual(result["entries"][0]["title"], "Old")
