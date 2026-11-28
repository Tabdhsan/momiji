#!/bin/bash
# Summarizes a stream's Chiaki log for comparing builds and settings.
#
# Capture (start before the stream, Ctrl-C after it ends):
#   adb -s <device-ip>:5555 shell cat /proc/net/snmp | grep '^Udp:' > before.snmp
#   adb -s <device-ip>:5555 logcat -c && adb -s <device-ip>:5555 logcat -v time -s 'Chiaki:*' > stream.log
#   adb -s <device-ip>:5555 shell cat /proc/net/snmp | grep '^Udp:' > after.snmp
# Report:
#   scripts/stream-report.sh stream.log [before.snmp after.snmp]

set -euo pipefail
log="$1"

minutes=$(awk '
	match($0, /^[0-9-]+ [0-9:.]+/) {
		split(substr($0, 7, 12), t, /[:.]/)
		s = t[1] * 3600 + t[2] * 60 + t[3]
		if (first == "") first = s
		last = s
	}
	END { d = last - first; if (d < 0) d += 86400; printf "%.2f", d / 60 }' "$log")
echo "Log span: $minutes min"

count() { grep -c -- "$1" "$log" || true; }
fec_failed=$(count "FEC failed")
fec_ok=$(count "FEC successful")
old=$(count "received old frame packet")
missing=$(count "Detected missing or corrupt frame")
echo "FEC failed: $fec_failed ($(awk -v n="$fec_failed" -v m="$minutes" 'BEGIN { if (m > 0) printf "%.1f", n / m }')/min), FEC successful: $fec_ok"
echo "Old frame packets discarded: $old"
echo "Missing/corrupt frame reports: $missing"

echo
echo "Arrival gaps ('frames arrived up to X ms apart', one per 10 s):"
{ grep -o "frames arrived up to [0-9.]* ms apart" "$log" || true; } | awk '{ print $5 }' | sort -n | awk '
	{ v[NR] = $1 }
	END { if (NR) printf "  n=%d median %.1f ms, p90 %.1f ms, max %.1f ms\n", NR, v[int((NR + 1) / 2)], v[int(NR * 0.9 + 0.999)], v[NR]; else print "  none" }'
{ grep -o "Decode latency: average [0-9.]* ms" "$log" || true; } | awk '{ s += $4; n++ } END { if (n) printf "  decode latency avg %.1f ms\n", s / n }'

echo
echo "Frame pacing (sums of the 10 s lines):"
{ grep "Frame pacing: mode" "$log" || true; } | sed -E 's/.*Frame pacing: //' | awk '
	{
		match($0, /mode [a-z]+/); mode = substr($0, RSTART + 5, RLENGTH - 5)
		match($0, /[0-9]+ frames shown/); shown += substr($0, RSTART, RLENGTH) + 0
		match($0, /dropped [0-9]+ overflow/); split(substr($0, RSTART, RLENGTH), a, " "); over += a[2]
		match($0, /\+ [0-9]+ catch-up/); split(substr($0, RSTART, RLENGTH), b, " "); cu += b[2]
		match($0, /queue avg [0-9.]+/); split(substr($0, RSTART, RLENGTH), c, " "); q += c[3]
		match($0, /added wait avg [0-9.]+/); split(substr($0, RSTART, RLENGTH), d, " "); w += d[4]
		match($0, /25-41 ms: [0-9]+/); split(substr($0, RSTART, RLENGTH), e, " "); g2 += e[3]
		match($0, />41 ms: [0-9]+/); split(substr($0, RSTART, RLENGTH), f, " "); g3 += f[3]
		match($0, /max [0-9.]+ ms; time/); split(substr($0, RSTART, RLENGTH), g, " "); if (g[2] + 0 > gm) gm = g[2] + 0
		match($0, /time paced [0-9]+/); split(substr($0, RSTART, RLENGTH), h, " "); tp += h[3]
		n++
	}
	END {
		if (!n) { print "  none (stock build)"; exit }
		printf "  mode %s, %d lines: %d frames shown, dropped %d overflow + %d catch-up\n", mode, n, shown, over, cu
		printf "  queue avg %.2f, added wait avg %.1f ms, time paced %.0f%%\n", q / n, w / n, tp / n
		printf "  gaps between shown frames: 25-41 ms %d, >41 ms %d, max %.1f ms\n", g2, g3, gm
	}'

echo
echo "Video reorder (sums of the 10 s lines):"
{ grep "Video reorder:" "$log" || true; } | awk '
	{
		for (i = 1; i <= NF; i++) {
			if ($i == "packets" && $(i + 1) == "put") put += $(i - 1)
			if ($i == "for" && $(i + 2) == "gaps") waits += $(i + 1)
			if ($i == "filled") filled += substr($(i - 1), 2)
			if ($i == "skipped") skipped += $(i + 1)
			if ($i == "late") late += $(i + 1)
			if ($i == "dropped") dropped += $(i + 1)
		}
		n++
	}
	END {
		if (!n) { print "  none (stock build or reorder off)"; exit }
		printf "  put back in order %d, gaps waited for %d (%d filled in time), skipped %d, late %d, dropped %d\n", put, waits, filled, skipped, late, dropped
	}'

echo
echo "Audio:"
echo "  hard skips: $(count "ms to catch up")"
{ grep -o "played [0-9.]* ms away" "$log" || true; } | awk '{ s += $2 } END { printf "  played away gently: %.0f ms\n", s }'
echo "  overflows: $(count "Audio Output Buffer Overflow")"

if [ $# -ge 3 ]; then
	echo
	b=$(awk '{ print $6 }' "$2" | tail -1)
	a=$(awk '{ print $6 }' "$3" | tail -1)
	echo "UDP RcvbufErrors: +$((a - b))"
fi
{ grep -o "Takion receive buffer is [0-9]* bytes" "$log" || true; } | tail -1 | sed 's/^/  /'
{ grep -o "Frame pacer asked the display for .*" "$log" || true; } | tail -1 | sed 's/^/  /' 
