#!/usr/bin/env bash
# Integration test for fullstack projects: runs the real binary against a copy of
# tests/fixtures/fullstack_sample with all LLM calls answered by tests/mock_llm_server.py
# (scenario "fullstack"), so no API key and no LLM network access is needed.
#
# What needs which tool:
#   db/        python3 only (always tested)
#   backend/   python3 + venv; flask and pytest come from PyPI on the first run
#              (skipped with a note when they cannot be installed)
#   frontend/  node + npm for the real tsc/vitest run. Without node, tsc is replaced by
#              tests/helpers/tsc_stand_in.py through a .buggai.json command override, so
#              the parser, the checklist and the cross-component context are still tested;
#              the frontend test run (vitest) is skipped.
#
# Optional live pass against a real provider (uses your LLM environment variables):
#   FULLSTACK_LIVE_TEST=1 tests/run_fullstack_test.sh
#
# Usage (from the repository root, after `make`):  tests/run_fullstack_test.sh
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUGGY="$ROOT/buggy"
FIXTURE="$ROOT/tests/fixtures/fullstack_sample"
WORK="$(mktemp -d)"
PORT_FILE="$WORK/port"
REQ_LOG="$WORK/requests.jsonl"
FAILS=0
SKIPS=0

[ -x "$BUGGY" ] || { echo "buggy is not built - run 'make' first"; exit 1; }

python3 -I "$ROOT/tests/mock_llm_server.py" "$PORT_FILE" "$REQ_LOG" &
SERVER_PID=$!
trap 'kill $SERVER_PID 2>/dev/null; rm -rf "$WORK"' EXIT
for _ in $(seq 50); do [ -s "$PORT_FILE" ] && break; sleep 0.1; done
BASE="http://127.0.0.1:$(cat "$PORT_FILE")"

FAKE_GEMINI="fake-gemini-key-AAAA"
FAKE_CLAUDE="sk-fake-claude-123456"
FAKE_OPENAI="sk-fake-openai-987654"
S=fullstack

DIR="$WORK/case"
PROJ="$DIR/proj"
mkdir -p "$DIR"
cp -r "$FIXTURE" "$PROJ"
cp "$ROOT/errorchecklist.txt" "$DIR/"     # the tool reads and extends the checklist in its cwd

# Same rule as the tool: a Windows node under /mnt/ (WSL) does not count.
NODE="$(command -v node 2>/dev/null || true)"
case "$NODE" in ""|/mnt/*) TSC_MODE="stand-in" ;; *) TSC_MODE="real" ;; esac
if [ "$TSC_MODE" = "stand-in" ]; then
    printf '{ "commands": { "frontend": { "tsc": "python3 -I %s/tests/helpers/tsc_stand_in.py" } } }\n' "$ROOT" \
        > "$PROJ/.buggai.json"
fi

OUT="$(cd "$DIR" && env -i PATH="$PATH" HOME="$HOME" \
    BUGGAI_DEBUGGER=gemini BUGGAI_REVIEWER=claude BUGGAI_VERIFIER=openai \
    GEMINI_API_KEY=$FAKE_GEMINI GEMINI_MODEL=mock-gemini \
    CLAUDE_API_KEY=$FAKE_CLAUDE CLAUDE_MODEL=mock-claude \
    OPENAI_API_KEY=$FAKE_OPENAI OPENAI_MODEL=mock-openai \
    BUGGAI_GEMINI_ENDPOINT=$BASE/$S/gemini/v1beta/openai/chat/completions \
    BUGGAI_CLAUDE_ENDPOINT=$BASE/$S/claude/v1/chat/completions \
    BUGGAI_OPENAI_ENDPOINT=$BASE/$S/openai/v1/chat/completions \
    OPENAI_BASE_URL=$BASE/$S/legacy \
    timeout 1800 "$BUGGY" --path "$PROJ" --fix "fix all errors" --runtime --json-out "$DIR/report.json" 2>&1)"
RC=$?
printf '%s\n' "$OUT" > "$WORK/run.log"

check() {  # check <description> <condition...>
    local desc="$1"; shift
    if "$@"; then echo "  ok   $desc"; else echo "  FAIL $desc"; FAILS=$((FAILS + 1)); fi
}
skip()    { echo "  skip $1"; SKIPS=$((SKIPS + 1)); }
has()     { grep -qF -- "$1" <<<"$OUT"; }
hasnt()   { ! grep -qF -- "$1" <<<"$OUT"; }
count()   { grep -cF -- "$1" <<<"$OUT"; }
infile()  { grep -qF -- "$2" "$PROJ/$1"; }
# report <python expression over r (report.json), checks, bugs, bug(file)>
report()  { python3 -I -c "import json,sys
r=json.load(open('$DIR/report.json'))
checks={c['name']: c for c in r['checks']}
bugs=r['bugs']
def bug(f): return [b for b in bugs if b['file']==f]
try: ok = bool($1)
except (KeyError, IndexError, TypeError): ok = False
sys.exit(0 if ok else 1)"; }
# reqs <python expression over rows (requests of this scenario)>
reqs()    { python3 -I -c "import json,sys
rows=[json.loads(l) for l in open('$REQ_LOG')]
rows=[r for r in rows if r['scenario']=='$S']
sys.exit(0 if ($1) else 1)"; }
ran()     { report "'$1' in checks and checks['$1']['status'] != 'skipped'"; }   # check ran (not skipped)

echo "== detection"
check "routed to the stack pipeline"          has "[STACK] fullstack project detected"
check "backend component (python)"            has "- backend  [python / python]  root: backend  service: backend  depends on: db"
check "frontend component (typescript)"       has "- frontend  [node / typescript]  root: frontend  service: frontend  depends on: backend"
check "db component (sql)"                    has "- db  [sql / sql]  root: db"
check "compose file with two services"        has "Compose file: docker-compose.yml (2 services)"
check "stack in the JSON report"              report "[c['name'] for c in r['stack']['components']] == ['backend', 'frontend', 'db']"

echo "== phases: setup and checks exactly once, no full re-checks in the fix loop"
check "phase 1 setup"                         has "PHASE 1/5: SETUP"
check "phase 2 checks"                        has "PHASE 2/5: CHECKS"
check "phase 3 collect + AI review"           has "PHASE 3/5: FEHLER SAMMELN + AI-REVIEW"
check "phase 4 fix loop"                      has "PHASE 4/5: FIX-LOOP"
check "phase 5 report"                        has "PHASE 5/5: REPORT"
check "db check ran exactly once"             test "$(count '--- db: sql ---')" -eq 1
check "tsc ran exactly once"                  test "$(count '--- frontend: tsc ---')" -eq 1
check "no full re-check after a fix"          hasnt "[VERIFY]"
check "phase times in the report"             report "all(k in r['phases'] for k in ['1 Setup', '2 Checks', '3 Sammeln + AI-Review', '4 Fix-Loop'])"

echo "== db: SQL migration error (check bug)"
check "dry run executed"                      ran "db: sql"
check "bug with file, line and SQL category"  report "any(b['line'] == 2 and b['source'] == 'check' and b['category'].startswith('sql') for b in bug('db/002_orders.sql'))"
check "Debugger received the migration"       reqs "any(r['role']=='debugger' and 'db/002_orders.sql' in r['files'] for r in rows)"
check "fix applied"                           infile db/002_orders.sql "CREATE TABLE orders"
check "migration bug fixed"                   report "bug('db/002_orders.sql')[0]['status'] == 'fixed'"
check ".sql: verified by the Verifier"        report "'Verifier' in bug('db/002_orders.sql')[0]['verification']"
check "original kept (backups/*.orig)"        grep -qF "CREATE TABEL" "$PROJ/backups/db/002_orders.sql.orig"
check "diff kept (backups/*.1.diff)"          grep -qF -- "-CREATE TABEL orders (" "$PROJ/backups/db/002_orders.sql.1.diff"

echo "== backend: import error (pytest, --runtime)"
if ran "backend: pytest"; then
    check "import error is a bug (local module)" report "any(b['line'] == 3 for b in bug('backend/app/main.py'))"
    check "import fixed"                      infile backend/app/main.py "from app.models import USERS"
    check ".py fix verified with py_compile"  report "any('py_compile' in b['verification'] for b in bugs if b['file'].endswith('.py') and b['status'] == 'fixed')"
else
    skip "backend tests: pytest not available (see 'Skipped steps' in $WORK/run.log)"
fi

echo "== AI review of the source code"
check "auditor request sent"                  reqs "any(r['role']=='auditor' for r in rows)"
check "backend logic reviewed"                reqs "any('backend/app/utils.py' in r['reviewed'] for r in rows if r['role']=='auditor')"
check "no tests / dependencies reviewed"      reqs "not any('node_modules' in f or '/tests/' in f or '.test.' in f for r in rows for f in r.get('reviewed', []))"
check "AI finding in the report"              report "any(b['source'] == 'ai_review' and b['line'] == 3 for b in bug('backend/app/utils.py')) or any(b['source'] == 'check' for b in bug('backend/app/utils.py'))"
check "context / unknown findings dropped"    report "not bug('nowhere.py') and not any(b['source'] == 'ai_review' for b in bug('backend/tests/test_utils.py'))"
check "slugify fixed"                         infile backend/app/utils.py '.replace(" ", "-")'
check "AI review summary in the report"       report "r['ai_review']['status'] == 'ok' and r['ai_review']['files'] >= 3"

echo "== frontend: type error from the API field rename (tsc: $TSC_MODE)"
if ran "frontend: tsc"; then
    check "bug located in format.ts:4"        report "any(b['line'] == 4 and b['category'].startswith('ts_') for b in bug('frontend/src/format.ts'))"
    check "type error fixed"                  infile frontend/src/format.ts '${user.full_name}'
    check "Debugger got the backend model"    reqs "any(r['role']=='debugger' and r['cross'] and 'frontend/src/format.ts' in r['files'] and 'backend/app/models.py' in r['files'] for r in rows)"
    check "Reviewer got the cross context"    reqs "any(r['role']=='reviewer' and r['cross'] for r in rows)"
    check "Verifier got the cross context"    reqs "any(r['role']=='verifier' and r['cross'] for r in rows)"
else
    check "frontend: tsc step ran"            false
fi

echo "== agent pipeline"
check "Debugger called"                       has "[Debugger gemini/mock-gemini] Fix für"
check "Reviewer approved"                     has "[Reviewer claude/mock-claude] APPROVE"
check "Verifier confirmed"                    has "[Verifier openai/mock-openai] bestätigt"
check "all roles in the request log"          reqs "{'debugger','reviewer','verifier','auditor'} <= {r['role'] for r in rows}"
check "no request contains an .env file"      reqs "not any('.env' in f for r in rows for f in r['files'])"
check "request size stays bounded"            reqs "all(r['prompt_chars'] < 200000 for r in rows)"
check "fixture itself untouched"              grep -qF "CREATE TABEL" "$FIXTURE/db/002_orders.sql"
check "exit code 0"                           test "$RC" -eq 0
check "no keys in the output"                 bash -c "! grep -qE '$FAKE_GEMINI|$FAKE_CLAUDE|$FAKE_OPENAI' '$WORK/run.log' '$DIR/report.json' '$DIR/report.md'"

echo "== report (Markdown + JSON + PDF, always)"
check "JSON report"                           report "r['schema'] == '2buggai-run/1' and r['status'] == 'completed'"
check "Markdown report"                       test -s "$DIR/report.md"
for section in "## Laufzeit pro Phase" "## Umgebung / Setup" "## Checks" "## AI-Review" "## Bugs"; do
    check "Markdown: $section"                grep -qF -- "$section" "$DIR/report.md"
done
check "summary matches the bugs"              report "r['summary']['bugs'] == len(bugs) and r['summary']['fixed'] == sum(b['status'] == 'fixed' for b in bugs) and r['summary']['fixed'] >= 2"
check "every bug has a known status"          report "all(b['status'] in ('fixed', 'rejected_by_reviewer', 'not_verified', 'not_fixed', 'open') for b in bugs)"
check "fixed bugs carry their diff"           report "all(b['diff'].startswith('---') for b in bugs if b['status'] == 'fixed')"
check "API calls and tokens counted"          report "r['api']['calls'] > 0 and r['api']['total_tokens'] > 0"
check "fix sections (fix_report) in the JSON" report "r['fix_report']['schema'] == 1 and len(r['fix_report']['fixes']) == len([b for b in bugs if b['status'] != 'open'])"
MIG="[x for x in r['fix_report']['fixes'] if x['file'] == 'db/002_orders.sql' and x['attempts']][0]"
check "migration: line 2 marked before/after" report "any(l['line'] == 2 and l['mark'] and 'TABEL' in l['text'] for h in $MIG['attempts'][0]['snippet']['hunks'] for l in h['old']) and any(l['line'] == 2 and l['mark'] and 'CREATE TABLE' in l['text'] for h in $MIG['attempts'][0]['snippet']['hunks'] for l in h['new'])"
check "report PDF has the fix sections"       grep -aqF "(2buggAI Fehlerbericht) Tj" "$DIR/report.pdf"
check "report paths printed"                  has "$DIR/report.md"
check "no keys in the PDFs"                   bash -c "! grep -aqE '$FAKE_GEMINI|$FAKE_CLAUDE|$FAKE_OPENAI' '$DIR'/*.pdf"

echo "== partial report: forced failure and Ctrl+C"
run_partial() {  # run_partial <dir> <extra args...>; env vars before the call
    local d="$1"; shift
    (cd "$d" && env -i PATH="$PATH" HOME="$HOME" BUGGAI_PIPELINE=off LLM_API_KEY=$FAKE_OPENAI LLM_MODEL=mock-llm \
        LLM_ENDPOINT=$BASE/$S/llm/v1 ${FORCE:+BUGGAI_FORCE_FAIL=$FORCE} \
        "$@" > "$d/run.log" 2>&1)
}
FAIL_DIR="$WORK/forced"; mkdir -p "$FAIL_DIR"; cp -r "$FIXTURE" "$FAIL_DIR/proj"; cp "$ROOT/errorchecklist.txt" "$FAIL_DIR/"
FORCE=checks run_partial "$FAIL_DIR" timeout 600 "$BUGGY" --path "$FAIL_DIR/proj" --fix "x" --no-ai-review --json-out "$FAIL_DIR/r.json"
FRC=$?
check "forced failure: exit code 2"          test "$FRC" -eq 2
check "forced failure: partial JSON"         python3 -I -c "import json,sys; r=json.load(open('$FAIL_DIR/r.json')); sys.exit(0 if r['status']=='failed' and 'BUGGAI_FORCE_FAIL' in r['error'] and r['setup'] is not None else 1)"
check "forced failure: partial Markdown"     grep -qF "Teil-Report" "$FAIL_DIR/r.md"

INT_DIR="$WORK/interrupt"; mkdir -p "$INT_DIR/proj/db"; cp "$ROOT/errorchecklist.txt" "$INT_DIR/"
printf 'SELECT 1;\n' > "$INT_DIR/proj/db/001.sql"
printf '{ "commands": { "sql": { "sql": "sleep 60" } } }\n' > "$INT_DIR/proj/.buggai.json"
START=$(date +%s)
FORCE= run_partial "$INT_DIR" timeout --preserve-status -s INT 6 "$BUGGY" --path "$INT_DIR/proj" --fix "x" --stack fullstack --no-ai-review --json-out "$INT_DIR/r.json"
IRC=$?
check "Ctrl+C: stops quickly"                test $(( $(date +%s) - START )) -lt 30
check "Ctrl+C: exit code 130"                test "$IRC" -eq 130
check "Ctrl+C: partial JSON (interrupted)"   python3 -I -c "import json,sys; r=json.load(open('$INT_DIR/r.json')); sys.exit(0 if r['status']=='interrupted' else 1)"
check "Ctrl+C: partial Markdown"             grep -qF "Abgebrochen" "$INT_DIR/r.md"
check "Ctrl+C: no sleep left behind"         bash -c "! pgrep -f 'slee[p] 60' >/dev/null"

echo "== optional live pass"
if [ "${FULLSTACK_LIVE_TEST:-}" = "1" ] && [ -n "${OPENAI_API_KEY:-}${LLM_API_KEY:-}" ]; then
    LIVE="$WORK/live"
    mkdir -p "$LIVE"
    cp -r "$FIXTURE" "$LIVE/proj"
    cp "$ROOT/errorchecklist.txt" "$LIVE/"
    (cd "$LIVE" && timeout 3600 "$BUGGY" --path "$LIVE/proj" --fix "fix all errors" --runtime --json-out "$LIVE/report.json" > "$LIVE/run.log" 2>&1)
    LIVE_RC=$?
    check "live run exits with 0"             test "$LIVE_RC" -eq 0
    check "live run fixed the migration"      grep -qiE "CREATE TABLE( IF NOT EXISTS)? orders" "$LIVE/proj/db/002_orders.sql"
    [ "$LIVE_RC" -eq 0 ] || cp "$LIVE/run.log" "$ROOT/fullstack_live_test.log"
else
    skip "live test (set FULLSTACK_LIVE_TEST=1 and OPENAI_API_KEY or LLM_API_KEY to run it)"
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "Fullstack test passed ($SKIPS part(s) skipped)."
else
    echo "$FAILS check(s) failed. Log: $WORK/run.log"
    trap 'kill $SERVER_PID 2>/dev/null' EXIT
fi
exit $((FAILS > 0))
