#!/bin/sh
# Oracle test: run cpi and pi (if installed) against the mock server and diff the provider requests.
# Also checks that cpi completes the tool loop and that pi can read cpi's session file.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
CPI="$HERE/../cpi"
T=$(mktemp -d)
PORT=18766
trap 'kill $MOCK 2>/dev/null; if [ -n "${KEEP:-}" ]; then echo "kept $T"; else rm -rf "$T"; fi' EXIT
mkdir -p "$T/agent" "$T/proj"
cat > "$T/agent/models.json" <<EOF
{"providers":{
 "mockoai":{"baseUrl":"http://127.0.0.1:$PORT/v1","api":"openai-completions","apiKey":"test","models":[{"id":"mock-model","reasoning":true}]},
 "mockant":{"baseUrl":"http://127.0.0.1:$PORT","api":"anthropic-messages","apiKey":"test","models":[{"id":"claude-mock","reasoning":true,"maxTokens":32000,"contextWindow":200000}]}
}}
EOF
python3 "$HERE/mock.py" $PORT "$T/rec" &
MOCK=$!
sleep 0.5
fail=0
norm() { # strip machine-specific docs paths
	python3 - "$1" <<'PY'
import json, re, sys
d = json.load(open(sys.argv[1]))
def fix(s): return re.sub(r"(Main documentation|Additional docs|Examples): \S+", r"\1: <pkg>", s)
def walk(x):
    if isinstance(x, dict): return {k: walk(v) for k, v in x.items()}
    if isinstance(x, list): return [walk(v) for v in x]
    if isinstance(x, str): return fix(x)
    return x
print(json.dumps(walk(d), indent=1))
PY
}
for model in mockoai/mock-model mockant/claude-mock; do
	rm -rf "$T/rec"
	(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" "$CPI" -p --model $model "say hi" </dev/null >"$T/out.txt" 2>&1)
	if [ "$(cat "$T/out.txt")" != "done" ]; then echo "FAIL $model: cpi output: $(cat "$T/out.txt")"; fail=1; fi
	norm "$T/rec/req-1.json" > "$T/cpi-1.json"
	norm "$T/rec/req-2.json" > "$T/cpi-2.json"
	hdrs() { grep -iE "^(anthropic-beta|anthropic-version|x-api-key|authorization|x-session-id|content-type): " "$1" | sort; }
	hdrs "$T/rec/req-1.headers" > "$T/cpi-h.txt"
	if command -v pi >/dev/null 2>&1; then
		rm -rf "$T/rec"
		(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" PI_OFFLINE=1 pi -p --no-extensions --model $model "say hi" </dev/null >/dev/null 2>&1)
		norm "$T/rec/req-1.json" > "$T/pi-1.json"
		norm "$T/rec/req-2.json" > "$T/pi-2.json"
		hdrs "$T/rec/req-1.headers" > "$T/pi-h.txt"
		if diff -u "$T/pi-h.txt" "$T/cpi-h.txt" > "$T/diff.txt"; then echo "ok   $model headers identical to pi"; else echo "DIFF $model headers:"; cat "$T/diff.txt"; fail=1; fi
		for i in 1 2; do
			if ! diff -u "$T/pi-$i.json" "$T/cpi-$i.json" > "$T/diff.txt"; then
				echo "DIFF $model request $i (pi vs cpi):"; head -40 "$T/diff.txt"; fail=1
			else echo "ok   $model request $i identical to pi"; fi
		done
	fi
done
# session compatibility: pi continues a session written by cpi
if command -v pi >/dev/null 2>&1; then
	rm -rf "$T/rec"
	sleep 1 # newer mtime than pi's session
	(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" "$CPI" -p --model mockoai/mock-model "fresh" </dev/null >/dev/null 2>&1)
	before=$(ls "$T/agent/sessions"/*/*.jsonl | wc -l)
	out=$(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" PI_OFFLINE=1 pi -p -c --no-extensions --model mockoai/mock-model "again" </dev/null 2>&1)
	after=$(ls "$T/agent/sessions"/*/*.jsonl | wc -l)
	if [ "$out" = "done" ] && [ "$before" = "$after" ]; then echo "ok   pi continued a cpi session"; else echo "FAIL pi -c on cpi session: $out ($before/$after files)"; fail=1; fi
	# the continued request must carry the earlier conversation
	grep -q '"fresh"' "$T/rec/req-1.json" || { echo "FAIL pi did not replay cpi history"; fail=1; }
	out=$(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" "$CPI" -p -c --model mockoai/mock-model "again" </dev/null 2>&1)
	if [ "$out" = "done" ]; then echo "ok   cpi continued a pi session"; else echo "FAIL cpi -c on pi session: $out"; fail=1; fi
fi
# json mode emits header + events
(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" "$CPI" --mode json --no-session --model mockoai/mock-model "x" </dev/null > "$T/ev.jsonl")
python3 - "$T/ev.jsonl" <<'PY' || fail=1
import json, sys
types = [json.loads(l)["type"] for l in open(sys.argv[1])]
want = ["session", "agent_start", "turn_start", "message_start", "message_end", "message_start"]
assert types[:6] == want, types[:8]
assert "tool_execution_end" in types and types[-1] == "agent_settled", types[-4:]
print("ok   json event stream")
PY
# compaction round trip: cpi compacts (RPC), pi continues and must send the summary
if command -v pi >/dev/null 2>&1; then
	echo '{"compaction":{"keepRecentTokens":5}}' > "$T/agent/settings.json"
	resp=$(cd "$T/proj" && printf '{"id":"c","type":"compact"}\n' | PI_CODING_AGENT_DIR="$T/agent" "$CPI" --mode rpc -c --model mockoai/mock-model 2>&1 | grep '"command":"compact"')
	rm -f "$T/agent/settings.json"
	case "$resp" in *'"success":true'*) echo "ok   cpi compacted the session";; *) echo "FAIL cpi compact: $resp"; fail=1;; esac
	rm -rf "$T/rec"
	out=$(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" PI_OFFLINE=1 pi -p -c --no-extensions --model mockoai/mock-model "after compaction" </dev/null 2>&1)
	if grep -q "compacted into the following summary" "$T/rec/req-1.json" 2>/dev/null; then echo "ok   pi replayed cpi's compaction"; else echo "FAIL pi did not replay compaction ($out)"; fail=1; fi
fi
# json event stream vs pi (ids, timestamps, durations and usage normalized)
if command -v pi >/dev/null 2>&1; then
	jnorm() {
		python3 - "$1" <<'PY'
import json, re, sys
def walk(x):
    if isinstance(x, dict):
        return {k: (0 if k in ("timestamp", "durationMs", "wall_time_seconds") else "<id>" if k in ("id", "cwd") else walk(v)) for k, v in x.items() if k not in ("usage", "cost")}
    if isinstance(x, list): return [walk(v) for v in x]
    if isinstance(x, str): return re.sub(r"(Main documentation|Additional docs|Examples): \S+", r"\1: <pkg>", x)
    return x
for line in open(sys.argv[1]):
    print(json.dumps(walk(json.loads(line)), sort_keys=True))
PY
	}
	(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" "$CPI" --mode json --no-session --model mockoai/mock-model "x" </dev/null > "$T/cj.jsonl")
	(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" PI_OFFLINE=1 pi --mode json --no-session --no-extensions --model mockoai/mock-model "x" </dev/null > "$T/pj.jsonl" 2>/dev/null)
	jnorm "$T/cj.jsonl" > "$T/cj.txt"; jnorm "$T/pj.jsonl" > "$T/pj.txt"
	if diff "$T/pj.txt" "$T/cj.txt" > "$T/diff.txt"; then echo "ok   json event stream identical to pi"; else
		echo "DIFF json event stream (pi < > cpi), $(grep -c '^[<>]' "$T/diff.txt") lines:"; head -c 3000 "$T/diff.txt"; echo; fail=1; fi
fi
# extension bridge vs pi with an explicit -e extension
if command -v pi >/dev/null 2>&1 && command -v node >/dev/null 2>&1; then
	mkdir -p "$T/ext"
	cat > "$T/ext/hello.ts" <<'EOF2'
import { Type } from "typebox";
export default function (pi) {
	pi.registerTool({ name: "hello", label: "hello", description: "Say hello", promptSnippet: "Greet people",
		promptGuidelines: ["Use hello to greet."], parameters: Type.Object({ name: Type.String({ description: "who" }) }),
		async execute(_id, { name }) { return { content: [{ type: "text", text: `Hello, ${name}!` }], details: {} }; } });
	pi.on("before_agent_start", (event) => { event.systemPromptOptions.sections.hello_ext = "Extension section text."; });
}
EOF2
	rm -rf "$T/rec"
	(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" "$CPI" -p --no-session -e "$T/ext/hello.ts" --model mockoai/mock-model "hi" </dev/null >/dev/null 2>&1)
	norm "$T/rec/req-1.json" > "$T/cpi-e.json"
	rm -rf "$T/rec"
	(cd "$T/proj" && PI_CODING_AGENT_DIR="$T/agent" PI_OFFLINE=1 pi -p --no-session --no-extensions -e "$T/ext/hello.ts" --model mockoai/mock-model "hi" </dev/null >/dev/null 2>&1)
	norm "$T/rec/req-1.json" > "$T/pi-e.json"
	if diff -u "$T/pi-e.json" "$T/cpi-e.json" > "$T/diff.txt"; then echo "ok   extension request identical to pi"; else echo "DIFF extension request:"; head -40 "$T/diff.txt"; fail=1; fi
fi
exit $fail
