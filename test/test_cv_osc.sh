#!/bin/sh
# The OSC bridge end to end: a test bank goes out over OSC into the bridge's own port and comes
# back as the bank "OSC test", where every CV must arrive. It also checks nothing echoes: the
# returned CVs are relayed, so the bridge never sends them out again.
set -e
cd "$(dirname "$0")/.."
port=$((19000 + $$ % 1000)); bank="cv osc test $$"; osc="OSC test $$"; log=build/cv_osc_test.log
build/cv pub "$bank" 4 >/dev/null &
pub=$!
sleep 0.3
build/cv-osc --send 127.0.0.1:$port --listen $port --bank "$osc" --only "$bank" --secs 3 2>"$log" &
bridge=$!
sleep 1.5
out=$(build/cv watch "$osc" 1.1)
wait $bridge; kill $pub 2>/dev/null || true; wait $pub 2>/dev/null || true
echo "$out"
fail=0
for key in test.sine test.ramp test.kick; do
  echo "$out" | grep -q "/siberia/cv_osc_test_$$/$key" || { echo "FAILED: $key didn't come back over OSC"; fail=1; }
done
echo "$out" | grep -q "/siberia/OSC" && { echo "FAILED: the bridge echoed its own bank"; fail=1; }
rate=$(echo "$out" | awk '/Ramp|ramp/ && /\/s/ { for (i = 1; i <= NF; i++) if ($i ~ /\/s$/) { sub("/s", "", $i); print $i; exit } }')
[ -n "$rate" ] && [ "$rate" -ge 40 ] || { echo "FAILED: the ramp arrived at ${rate:-no} updates a second"; fail=1; }
tail -1 "$log"
[ $fail = 0 ] && echo "OK: the OSC bridge carries CVs both ways"
exit $fail
