**English** | [Русский](README.ru.md)

# Control page and HTTP API

Fully portable: everything hardware-dependent arrives here through `/tmp/vrec.json`, written by the
application, and through command files (`/tmp/vrec.ptz`, `/tmp/vrec.light`, ...). Neither the page
nor `cgi-bin/api` knows the platform.

```
www/index.html        the page
www/lang/<code>.js    page translations
www/cgi-bin/api       CGI for busybox httpd: request parsing, common parts, group dispatcher
api.d/<group>.sh      handlers of a group; api sources the needed one by calling use <group>
lib/json.sh           js, jsn — writing JSON; jf, jfv — parsing (needs bin/jsonfilter)
```

## What to put on the camera

The handler of a group this board does not have is simply not copied — `use` will not find it
and will return 404 for that address. The page does not draw controls for a missing feature:
it looks at whether the corresponding object is in `/tmp/vrec.json`, and it will not be, because the
module was not built (`*_json()` with `FEAT_*` disabled is an empty stub).

The mapping between `FEAT_*` and handlers:

| FEAT_* | api.d |
|---|---|
| always | `sys.sh`, `status.sh`, `video.sh`, `files.sh`, `net.sh` |
| `FEAT_PTZ` | `ptz.sh` |
| `FEAT_ZOOM` | `zoom.sh` |
| `FEAT_NPU` | `npu.sh` |
| `FEAT_MOTION` | `zones.sh` |
| `FEAT_LIGHT` | `light.sh` |
| `FEAT_AUDIO` | `audio.sh` |
| `FEAT_SPEAKER` | `speaker.sh` |
| `FEAT_PHOTO` | `snap.sh` |
| `FEAT_OSD` | `osd.sh` |
| `FEAT_WEBRTC` | `webrtc.sh` |

This way the ST426 (without zoom, audio, speaker and light) gets the page without four sections, without changing
a single line in either `index.html` or `api`.

## Interface language

The page is in English; the other languages are dictionaries in `lang/` (Russian for now). The language is chosen in the
page header and remembered in the browser; the first time it is taken from the browser settings, English if there is no match.

- In the script a string is written as ``T('text')`` or ``T`text ${x}` ``, in the HTML — as plain text or an attribute
  (`title`, `placeholder`, `data-help`). The key in the dictionary is the English string, values are `{0}`, `{1}`…
- A string without a translation is shown in English.
- A new language: `lang/<code>.js` modelled on `ru.js` and a line in `LANGS` at the top of `index.html`.
- API error messages are always in English.
