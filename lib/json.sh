# custom/lib/json.sh — writing and parsing JSON in scripts (ROADMAP_SD 5.46). Sourced, not executed:
#   if [ -r $CUSTOM/lib/json.sh ]; then . $CUSTOM/lib/json.sh; else <stub or error>; fi
# The file check is so that the network script on an SD card without lib/ does not abort at "." (ash exits on that).
#   js <string>    quoted JSON string: \ and " are escaped, newline → \n, tab → \t, other
#                  control characters are removed
#   jsn <string>   same, empty string → null
# One awk per call if the string has something to escape (otherwise no processes): mqtt.sh calls js for every
# discovery entity.
#
# Parsing is jsonfilter from OpenWrt with the patches in tools/jsonfilter-patches (built by tools/build_jsonfilter.sh, custom/bin):
#   jf -e '@.zoom.target'             value: a string without quotes, an object or array as in the source, without spaces;
#                                     reads stdin or -i <file>; missing key or null value — empty
#   jf -e 'T=@.a' -e 'S=@.b'          "export T=5; export S='text'; " for eval; reset the variables before eval — for
#                                     a missing key there will be no assignment. The variables go into the environment
#                                     of child processes: give them names that nobody there expects
#   jf -e 'L=@.events[*].zone'        all matches as one list: L=2\ 2\ 1; a boolean is 1 or 0
#   jfv -e 'T=@.a' -e 'N=@.b'         same without the word export. Only for numbers: sed cannot tell "; export " between
#                                     assignments from the same text inside a string
#   jf -j ...                         each value is JSON text: a string in quotes, null as the word null, not as
#                                     emptiness (emptiness checks are no good with -j)
# Without the utility jf is silent and parses yield nothing; whoever cares checks [ -x $JF ] on their own (api answers 500).

js() {
    case "$1" in            # strings without quotes, \ and control characters go as is, without awk (api calls js often)
    *[[:cntrl:]\"\\]*) ;;
    *) printf '"%s"' "$1"; return ;;
    esac
    printf '%s' "$1" | awk 'BEGIN { ORS = ""; print "\"" }
        { if (NR > 1) print "\\n"
          gsub(/[\001-\010\013-\037]/, ""); gsub(/\\/, "\\\\"); gsub(/"/, "\\\""); gsub(/\t/, "\\t"); print }
        END { print "\"" }'
}

jsn() { [ -n "$1" ] && js "$1" || echo null; }

# Path to jsonfilter: the sourcing script may set JF or CUSTOM in advance (api does that),
# otherwise it is derived from the location of json.sh itself — it lives in <CUSTOM>/lib/. It must not be hardcoded:
# the medium is mounted differently (V851SE — /media/custom, ST426 — /mnt/sdcard/custom).
if [ -z "${JF:-}" ]; then
    if [ -n "${CUSTOM:-}" ]; then
        JF=$CUSTOM/bin/jsonfilter
    else
        # $0 is the script that sourced us, so we go from the path of this file if the shell
        # knows it (ash has no $BASH_SOURCE), otherwise from $0 one level up from lib/.
        case "$0" in */*) _jd=${0%/*} ;; *) _jd=. ;; esac
        JF=$(cd "$_jd/.." 2>/dev/null && pwd)/bin/jsonfilter
        [ -x "$JF" ] || JF=/media/custom/bin/jsonfilter   # as before: compatibility with V851SE
    fi
fi
jf() { $JF -q "$@" 2>/dev/null; }
jfv() { jf "$@" | sed 's/^export //; s/; export /; /g'; }
