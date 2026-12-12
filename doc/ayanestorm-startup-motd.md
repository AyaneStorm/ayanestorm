# AyaneStorm startup Message of the Day

## Source of the outdated announcements

The December 10, 2026 startup log (`%APPDATA%\AyaneStorm_x64\logs\AyaneStorm.log`, line 456) records HTTP 403 for `http://phoenixviewer.com/app/fsdata/data.xml`. On download failure, `FSData::processResponder` loads `%APPDATA%\AyaneStorm_x64\user_settings\fsdata.xml`. The cached file was last modified July 1, 2025 and contains the NAKSAN PRIDE K-Pop Festival announcement at line 2254 under `RandomMOTD`.

## Firestorm comparison and HTTP 403

On December 10, 2026, curl GET requests to the same `data.xml` endpoint used the cache timestamp from the startup log as `If-Modified-Since`. Changing only `User-Agent` for each protocol produced these responses:

| User-Agent | HTTP | HTTPS |
| --- | --- | --- |
| `AyaneStorm` | 403 | 403 |
| `Firestorm` | 200 | 200 |

Cloudflare returned HTML for the 403. The successful requests returned XML with a December 7, 2026 `Last-Modified` header. The comparison used curl without launching either viewer. The endpoint rejects the AyaneStorm user agent in this test even over HTTPS.

AyaneStorm and Firestorm both set the core HTTP user agent from `APP_NAME`. Firestorm's current `master` uses HTTPS for `data.xml`. [AyaneStorm HTTP request code](../indra/llcorehttp/_httpoprequest.cpp#L535) · [Firestorm application name](https://github.com/FirestormViewer/phoenix-firestorm/blob/master/indra/llcommon/indra_constants.h#L33) · [Firestorm HTTP request code](https://github.com/FirestormViewer/phoenix-firestorm/blob/master/indra/llcorehttp/_httpoprequest.cpp#L497) · [Firestorm data URL](https://github.com/FirestormViewer/phoenix-firestorm/blob/master/indra/newview/fsdata.cpp#L69)

## Startup code path

- [`FSData::startDownload`](../indra/newview/fsdata.cpp#L296) requests Firestorm's `data.xml`. [`FSData::processResponder`](../indra/newview/fsdata.cpp#L89) handles the cache fallback.
- [`FSData::processData`](../indra/newview/fsdata.cpp#L414) sets `gAgent.mMOTD` from `MOTD` or picks a `RandomMOTD` entry. `EventsMOTD` entries can override it during their date windows. `RandomMOTD` entries are plain strings with no expiry check.
- [`llstartup.cpp`](../indra/newview/llstartup.cpp#L2645) passes `gAgent.mMOTD` to the loading screen while connecting to the region. The separate status label is `LoginConnectingToRegion` in [`strings.xml`](../indra/newview/skins/default/xui/en/strings.xml#L128).
