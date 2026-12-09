#!/usr/bin/env bash
# Testet die Multi-Agent-Pipeline gegen einen lokalen Mock-Server.
# Es werden nur Fake-Keys verwendet; die Umgebung wird mit env -i geleert,
# damit keine echten Keys aus ~/.bashrc in die Tests gelangen.
#
# Aufruf (aus dem Repo-Root, nach `make`):  tests/run_mock_tests.sh
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUGGY="$ROOT/buggy"
WORK="$(mktemp -d)"
PORT_FILE="$WORK/port"
REQ_LOG="$WORK/requests.jsonl"
FAILS=0

[ -x "$BUGGY" ] || { echo "buggy nicht gebaut – erst 'make' ausführen"; exit 1; }

python3 -I "$ROOT/tests/mock_llm_server.py" "$PORT_FILE" "$REQ_LOG" &
SERVER_PID=$!
trap 'kill $SERVER_PID 2>/dev/null; rm -rf "$WORK"' EXIT
for _ in $(seq 50); do [ -s "$PORT_FILE" ] && break; sleep 0.1; done
PORT="$(cat "$PORT_FILE")"
BASE="http://127.0.0.1:$PORT"

FAKE_GEMINI="fake-gemini-key-AAAA"
FAKE_CLAUDE="sk-fake-claude-123456"
FAKE_OPENAI="sk-fake-openai-987654"

# Kleines C-Programm mit fehlendem Semikolon
make_project() {
    local dir="$1"
    mkdir -p "$dir/proj"
    cp "$ROOT/errorchecklist.txt" "$dir/"
    cat > "$dir/proj/main.c" <<'EOF'
#include <stdio.h>

int main(void) {
    int x = 5;
    printf("%d\n", x);
    return 0
}
EOF
}

pipeline_env() {
    local s="$1"
    echo BUGGAI_DEBUGGER=gemini BUGGAI_REVIEWER=claude BUGGAI_VERIFIER=openai \
         GEMINI_API_KEY=$FAKE_GEMINI GEMINI_MODEL=mock-gemini \
         CLAUDE_API_KEY=$FAKE_CLAUDE CLAUDE_MODEL=mock-claude \
         OPENAI_API_KEY=$FAKE_OPENAI OPENAI_MODEL=mock-openai \
         BUGGAI_GEMINI_ENDPOINT=$BASE/$s/gemini/v1beta/openai/chat/completions \
         BUGGAI_CLAUDE_ENDPOINT=$BASE/$s/claude/v1/chat/completions \
         BUGGAI_OPENAI_ENDPOINT=$BASE/$s/openai/v1/chat/completions \
         OPENAI_BASE_URL=$BASE/$s/legacy
}

# run_case <name> <env...>  -> setzt OUT, RC, DIR
run_case() {
    local name="$1"; shift
    DIR="$WORK/$name"
    make_project "$DIR"
    OUT="$(cd "$DIR" && env -i PATH="$PATH" HOME="$HOME" "$@" \
           timeout 300 "$BUGGY" --path "$DIR/proj" --fix "missing semicolon" --max-iterations 5 ${EXTRA_ARGS:-} 2>&1)"
    RC=$?
    printf '%s\n' "$OUT" > "$WORK/$name.log"
}

check() {  # check <name> <beschreibung> <bedingung...>
    local name="$1" desc="$2"; shift 2
    if "$@"; then echo "  ok   $desc"; else echo "  FAIL $desc"; FAILS=$((FAILS + 1)); fi
}
has()     { grep -qF -- "$1" <<<"$OUT"; }
hasnt()   { ! grep -qF -- "$1" <<<"$OUT"; }
fixed()   { grep -qF 'return 0;' "$DIR/proj/main.c"; }
unfixed() { grep -qxF '    return 0' "$DIR/proj/main.c"; }
reqs()    { python3 -I -c "import json,sys
rows=[json.loads(l) for l in open('$REQ_LOG')]
rows=[r for r in rows if r['scenario']=='$1']
sys.exit(0 if ($2) else 1)"; }

echo "== normal: Debugger -> Reviewer APPROVE -> Verifier bestätigt"
run_case normal $(pipeline_env normal)
check normal "Debugger-Log"                has "[Debugger gemini/mock-gemini] Fix für $DIR/proj/main.c"
check normal "Reviewer APPROVE"            has "[Reviewer claude/mock-claude] APPROVE"
check normal "Verifier bestätigt"          has "[Verifier openai/mock-openai] bestätigt"
check normal "Fehler behoben (redetect)"   has "-> fixed"
check normal "Datei korrigiert"            fixed
check normal "Pipeline-Konfig beim Start"  has "[PIPELINE] Debugger=gemini/mock-gemini Reviewer=claude/mock-claude Verifier=openai/mock-openai"
check normal "Nutzungsstatistik"           has "Debugger gemini/mock-gemini: 1 Aufruf(e), Tokens: 150"
check normal "kein temperature/top_p"      reqs normal "all('temperature' not in r['keys'] and 'top_p' not in r['keys'] for r in rows)"
check normal "OpenAI: max_completion_tokens" reqs normal "all(r['max_completion_tokens']==8000 and r['max_tokens'] is None for r in rows if r['provider']=='openai')"
check normal "Gemini: max_tokens 16000"    reqs normal "all(r['max_tokens']==16000 for r in rows if r['provider']=='gemini')"
check normal "Claude: max_tokens 8000"     reqs normal "all(r['max_tokens']==8000 for r in rows if r['provider']=='claude')"
check normal "Bearer-Key je Anbieter"      reqs normal "all(r['auth']=='Bearer '+{'gemini':'$FAKE_GEMINI','claude':'$FAKE_CLAUDE','openai':'$FAKE_OPENAI','legacy':'$FAKE_OPENAI'}[r['provider']] for r in rows)"
check normal "Report über Legacy-Endpoint" reqs normal "any(r['role']=='report' and r['path']=='/normal/legacy/v1/chat/completions' for r in rows)"

echo "== changes: Reviewer fordert Änderungen, Debugger überarbeitet einmal"
run_case changes $(pipeline_env changes)
check changes "CHANGES_REQUESTED (2 Findings)" has "[Reviewer claude/mock-claude] CHANGES_REQUESTED (2 Findings)"
check changes "Findings gelistet"          has "[medium] main.c: Fix touches unrelated code"
check changes "Überarbeitung"              has "[Debugger] Überarbeitung"
check changes "zweites Review APPROVE"     has "[Reviewer] APPROVE"
check changes "Verifier bestätigt"         has "bestätigt"
check changes "Datei korrigiert"           fixed
check changes "Revision enthält Findings"  reqs changes "sum(r['revision'] for r in rows if r['role']=='debugger')==1"
check changes "genau 2 Debugger-Aufrufe"   reqs changes "sum(r['role']=='debugger' for r in rows)==2"

echo "== reject: Verifier lehnt ab"
run_case reject $(pipeline_env reject)
check reject "Verifier abgelehnt"          has "[Verifier openai/mock-openai] abgelehnt: Diff does not address the root cause"
check reject "Remaining issues gelistet"   has "- semicolon still missing elsewhere"
check reject "Fix-Loop gibt auf"           has "Could not fix error"
check reject "Datei unverändert"           unfixed
check reject "kein Absturz"                test "$RC" -eq 0

echo "== badjson: ungültiges JSON vom Debugger, nächster Versuch klappt"
run_case badjson $(pipeline_env badjson)
check badjson "Ungültiges JSON geloggt"    has "[Debugger gemini/mock-gemini] Ungültiges JSON in der Antwort"
check badjson "Attempt 2 läuft"            has "Attempt 2/5"
check badjson "Datei korrigiert"           fixed

echo "== length: finish_reason=length"
run_case length $(pipeline_env length)
check length "Abschneiden geloggt"         has "Antwort abgeschnitten – Token-Limit (max_tokens=16000)"
check length "Datei korrigiert"            fixed

echo "== retry429: HTTP 429 mit Retry"
run_case retry429 $(pipeline_env retry429)
check retry429 "429 geloggt"               has "HTTP 429: Rate limit exceeded – neuer Versuch in 1s (2/4)"
check retry429 "im selben Attempt behoben" hasnt "Attempt 2/5"
check retry429 "Datei korrigiert"          fixed

echo "== badpath: Debugger liefert unbekannten Pfad"
run_case badpath $(pipeline_env badpath)
check badpath "Pfad verworfen"             has "Verworfen: Pfad '../../etc/passwd' war nicht Teil des Requests"
check badpath "kein Reviewer-Aufruf"       reqs badpath "not any(r['role']=='reviewer' for r in rows)"
check badpath "Fix-Loop bricht ab"         has "ein neuer Versuch ändert daran nichts. Fix-Loop für"
check badpath "nur 1 Debugger-Aufruf"      reqs badpath "sum(r['role']=='debugger' for r in rows)==1"
check badpath "Datei unverändert"          unfixed
check badpath "kein Absturz"               test "$RC" -eq 0

echo "== auth401: Debugger-Key ungültig -> Abbruch nach dem ersten Versuch"
run_case auth401 $(pipeline_env auth401)
check auth401 "Abbruch-Meldung mit Rolle"   has "[ABBRUCH] Debugger gemini/mock-gemini: HTTP 401"
check auth401 "Hinweis Key/Modellname"      has "API-Key und Modellname von 'gemini' prüfen"
check auth401 "Key im Text maskiert"        hasnt "$FAKE_GEMINI"
check auth401 "nur 1 Debugger-Aufruf"       reqs auth401 "sum(r['role']=='debugger' for r in rows)==1"
check auth401 "kein Attempt 2"              hasnt "Attempt 2/5"
check auth401 "kein Reviewer-Aufruf"        reqs auth401 "not any(r['role']=='reviewer' for r in rows)"
check auth401 "Datei unverändert"           unfixed
check auth401 "Exit-Code 2"                 test "$RC" -eq 2

echo "== verifier503: Verifier nicht erreichbar -> Fix wird trotzdem angewendet"
EXTRA_ARGS="--json-out $WORK/verifier503.json"
run_case verifier503 $(pipeline_env verifier503)
EXTRA_ARGS=""
check verifier503 "Warnung ausgegeben"      has "Verifier nicht erreichbar, Fix ohne Verifier geprüft"
check verifier503 "Wiederholungen vor Aufgabe" has "HTTP 503: Service Unavailable – neuer Versuch in 1s (2/4)"
check verifier503 "Fix angewendet, Build ok" has "-> fixed"
check verifier503 "Datei korrigiert"        fixed
check verifier503 "kein Abbruch"            hasnt "[ABBRUCH]"
check verifier503 "Hinweis im JSON-Report"  python3 -I -c "import json,sys
r=json.load(open('$WORK/verifier503.json'))
a=r['fix_report']['fixes'][0]['attempts'][0]
sys.exit(0 if a['applied'] and a['verification']['skipped'] and 'Verifier nicht erreichbar' in a['verification']['note'] else 1)"
check verifier503 "Exit-Code 0"             test "$RC" -eq 0

echo "== credit: HTTP 400 vom Reviewer (Claude-Fehlertext)"
run_case credit $(pipeline_env credit)
check credit "Fehlertext sichtbar"         has "HTTP 400: Your credit balance is too low"
check credit "Key im Fehlertext maskiert"  has "(key ***)"
check credit "kein Absturz"                test "$RC" -eq 0

echo "== legacy: keine BUGGAI_*-Variable -> Einzelmodell wie bisher"
run_case legacy OPENAI_API_KEY=$FAKE_OPENAI OPENAI_MODEL=mock-legacy OPENAI_BASE_URL=$BASE/legacy/legacy
check legacy "keine Pipeline"              hasnt "[PIPELINE]"
check legacy "kein Reviewer/Verifier"      reqs legacy "all(r['role'] in ('debugger','report') for r in rows)"
check legacy "Chat-Completions-Pfad"       reqs legacy "all(r['path']=='/legacy/legacy/v1/chat/completions' for r in rows)"
check legacy "Datei korrigiert"            fixed

echo "== off: BUGGAI_PIPELINE=off -> Einzelmodell mit LLM_*"
run_case off BUGGAI_PIPELINE=off LLM_API_KEY=$FAKE_OPENAI LLM_MODEL=mock-llm LLM_ENDPOINT=$BASE/off/llm/v1beta/openai
check off "keine Pipeline"                 hasnt "[PIPELINE]"
check off "LLM_ENDPOINT + /chat/completions" reqs off "rows and all(r['path']=='/off/llm/v1beta/openai/chat/completions' and r['model']=='mock-llm' for r in rows)"
check off "Gemini-Stil: max_tokens"        reqs off "all(r['max_tokens']==16000 for r in rows)"
check off "Datei korrigiert"               fixed

echo "== missing: fehlende Variable beim Start"
run_case missing BUGGAI_DEBUGGER=gemini GEMINI_API_KEY=$FAKE_GEMINI CLAUDE_API_KEY=$FAKE_CLAUDE OPENAI_API_KEY=$FAKE_OPENAI
check missing "GEMINI_MODEL genannt"       has "GEMINI_MODEL ist nicht gesetzt (benötigt für Debugger = gemini)"
check missing "Abbruch vor dem Build"      hasnt "ANALYZING FOLDER"
check missing "Exit-Code 2"                test "$RC" -eq 2

echo "== detect-components: DB/Backend/Frontend ohne LLM"
C="$WORK/comp"; mkdir -p "$C/api/target" "$C/ui/node_modules/x"
printf 'services:\n  db:\n    image: postgres:16\n  search:\n    image: docker.elastic.co/elasticsearch/elasticsearch:8.11.0\n  mq:\n    image: "rabbitmq:3-management"\n  files:\n    image: minio/minio\n  cache:\n    image: redis\n  web:\n    image: nginx:1.27\n  app:\n    build: ./api\n    depends_on: [db]\n  ocrworker:\n    build:\n      context: .\n    image: ocr:latest\n  ready:\n    image: redis:7\n    depends_on:\n      mq:\n        condition: service_healthy\n      webui:\n        condition: service_started\n  webui:\n    image: nginx:1.27\n' > "$C/compose.yml"
printf '<project>spring-boot<java.version>21</java.version></project>' > "$C/api/pom.xml"; touch "$C/api/target/X.java"
printf '{"dependencies":{"@angular/core":"^18.0.0"}}' > "$C/ui/package.json"; touch "$C/ui/node_modules/x/i.ts"
COMP_OUT="$(env -i PATH="$PATH" "$BUGGY" "$C" --detect-components --json-out "$WORK/comp.json" 2>&1)"
check comp "Tabelle: Spring Boot java 21"  bash -c "grep -qE '^api +\| backend +\| - +\| maven +\| spring-boot +\| java 21' <<<\"\$0\"" "$COMP_OUT"
check comp "Tabelle: postgres 16"          bash -c "grep -qE '^\. +\| db .*postgres +\| 16' <<<\"\$0\"" "$COMP_OUT"
check comp "Tabelle: search/queue/storage/proxy" bash -c "grep -qE '^\. +\| search .*elasticsearch +\| 8.11.0' <<<\"\$0\" && grep -qE '^\. +\| queue .*rabbitmq +\| 3-management' <<<\"\$0\" && grep -qE '^\. +\| storage .*minio' <<<\"\$0\" && grep -qE '^\. +\| proxy .*nginx +\| 1.27' <<<\"\$0\"" "$COMP_OUT"
check comp "ready/webui (hängen an app) nicht als Infrastruktur" bash -c "[ \$(grep -cE '^\. +\| db .*redis' <<<\"\$0\") -eq 1 ] && [ \$(grep -cE '^\. +\| proxy ' <<<\"\$0\") -eq 1 ]" "$COMP_OUT"
check comp "Tabelle: app-Dienste (build:)"  bash -c "grep -qE '^\. +\| app .*\| app +\| -' <<<\"\$0\" && grep -qE '^\. +\| app .*\| ocrworker +\| -' <<<\"\$0\"" "$COMP_OUT"
check comp "JSON: angular ohne node_modules" python3 -I -c "import json,sys; c={x['path']:x for x in json.load(open(sys.argv[1]))['components']}; sys.exit(0 if c['ui']['framework']=='angular' and c['ui']['languages']=={} else 1)" "$WORK/comp.json"

echo "== compose: nur Infrastruktur starten (ready hängt an app), docker ist ein Ersatzskript"
S="$WORK/stack"; mkdir -p "$S/bin" "$S/proj/ui"
printf '#!/bin/sh\necho "docker $*" >> "%s/calls.log"\n[ "$2" = ps ] && exit 0\necho "Cannot connect to the Docker daemon at unix:///var/run/docker.sock. Is the docker daemon running?"\nexit 1\n' "$S" > "$S/bin/docker"
chmod +x "$S/bin/docker"
printf 'services:\n  db:\n    image: postgres:16\n    healthcheck:\n      test: pg_isready\n  mq:\n    image: rabbitmq:3\n  app:\n    build: .\n    ports: ["8080:8080"]\n    depends_on:\n      - db\n  webui:\n    build: ./ui\n  ready:\n    image: busybox\n    depends_on:\n      - app\n      - webui\n  ready2:\n    image: redis\n    depends_on: [ready]\n' > "$S/proj/compose.yml"
echo '{"dependencies":{"@angular/core":"^18.0.0"}}' > "$S/proj/ui/package.json"
OUT="$(cd "$S" && env -i PATH="$S/bin:$PATH" HOME="$HOME" OPENAI_API_KEY=$FAKE_OPENAI OPENAI_MODEL=mock-legacy \
       OPENAI_BASE_URL=$BASE/compose/legacy timeout 120 "$BUGGY" --path "$S/proj" --fix "fix all errors" 2>&1)"
printf '%s\n' "$OUT" > "$WORK/compose.log"
check compose "up nur mit --no-deps und den Infra-Diensten" grep -qxF 'docker compose up -d --wait --no-deps db mq' "$S/calls.log"
check compose "app/webui/ready/ready2 nicht gestartet"     bash -c "! grep -E '^docker compose up' '$S/calls.log' | grep -qE 'app|webui|ready'"
check compose "Frontend nicht gebaut (Infrastruktur fehlgeschlagen)" has "frontend ui: nicht gebaut"

echo "== kotlin: Spring Boot + Gradle (Kotlin DSL), Typfehler in Main.kt (./gradlew-Ersatz, offline)"
if command -v javac >/dev/null && command -v jar >/dev/null; then
    DIR="$WORK/kotlin"; mkdir -p "$DIR/out"
    cp "$ROOT/errorchecklist.txt" "$DIR/"; cp -r "$ROOT/tests/fixtures/kotlin_sample" "$DIR/proj"
    # Ersatz-JDK 21 (das System-Java hat eine andere Version): der Build muss damit laufen, nicht mit dem System-Java
    mkdir -p "$DIR/jvm/java-21-openjdk-test/bin" && printf '#!/bin/sh\n' > "$DIR/jvm/java-21-openjdk-test/bin/java" && chmod +x "$DIR/jvm/java-21-openjdk-test/bin/java"
    OUT="$(cd "$DIR" && env -i PATH="$PATH" HOME="$HOME" JVM_DIR_OVERRIDE="$DIR/jvm" OPENAI_API_KEY=$FAKE_OPENAI OPENAI_MODEL=mock-legacy \
           OPENAI_BASE_URL=$BASE/kotlin/legacy timeout 300 "$BUGGY" --path "$DIR/proj" --fix "fix all errors" \
           --run-timeout 60 --json-out "$DIR/out/report.json" 2>&1)"
    RC=$?
    printf '%s\n' "$OUT" > "$WORK/kotlin.log"
    check kotlin "Komponente: gradle, spring-boot, java + kotlin" bash -c "grep -qE '^\. +\| backend +\| java:1 kotlin:1 +\| gradle +\| spring-boot' <<<\"\$0\"" "$OUT"
    check kotlin "Setup baut mit ./gradlew"    has "./gradlew build -x test"
    check kotlin "JAVA_HOME = JDK 21 aus jvmToolchain" grep -qxF "$DIR/jvm/java-21-openjdk-test" "$DIR/proj/build/java_home"
    check kotlin "kein JDK-Umgebungsproblem"   bash -c "! grep -q env_jdk_incompatible <<<\"\$0\"" "$OUT"
    check kotlin "Sprache java (JVM-Ablauf)"   has "[LANGUAGE] java"
    check kotlin "Kotlin-Fehler klassifiziert" has "- kotlin_type_mismatch"
    check kotlin "Datei und Zeile im Report"   python3 -I -c "import json,sys
r=json.load(open('$DIR/out/report.json'))
f=[x for x in r['fix_report']['fixes'] if x['error_name']=='kotlin_type_mismatch'][0]
sys.exit(0 if f['file'].endswith('src/main/kotlin/demo/Main.kt') and 4 in f['lines'] else 1)"
    check kotlin "Fix-Loop behebt den Fehler"  has "-> fixed"
    check kotlin "Main.kt korrigiert"          grep -qF 'val count: Int = 3' "$DIR/proj/src/main/kotlin/demo/Main.kt"
    check kotlin "kein Absturz"                test "$RC" -eq 0
else
    echo "  skip javac/jar fehlen"
fi

echo "== kotlin: JDK nicht installiert -> sudo scheitert, Download ohne root (sudo/curl sind Ersatzskripte)"
if command -v javac >/dev/null && command -v jar >/dev/null; then
    # jdk_case <name> <curl-ok|curl-fail>; setzt DIR/OUT
    jdk_case() {
        DIR="$WORK/$1"; mkdir -p "$DIR/out" "$DIR/bin" "$DIR/jvm" "$DIR/home" "$DIR/tarsrc/jdk-21.0.1+12/bin"
        cp "$ROOT/errorchecklist.txt" "$DIR/"; cp -r "$ROOT/tests/fixtures/kotlin_sample" "$DIR/proj"
        printf '#!/bin/sh\n' > "$DIR/tarsrc/jdk-21.0.1+12/bin/java"; chmod +x "$DIR/tarsrc/jdk-21.0.1+12/bin/java"
        tar -czf "$DIR/jdk.tar.gz" -C "$DIR/tarsrc" jdk-21.0.1+12
        printf '#!/bin/sh\necho "sudo $*" >> "%s/calls.log"\nexit 1\n' "$DIR" > "$DIR/bin/sudo"
        if [ "$2" = curl-ok ]; then printf '#!/bin/sh\necho "curl $*" >> "%s/calls.log"\ncat "%s/jdk.tar.gz"\n' "$DIR" "$DIR" > "$DIR/bin/curl"
        else printf '#!/bin/sh\necho "curl $*" >> "%s/calls.log"\nexit 22\n' "$DIR" > "$DIR/bin/curl"; fi
        chmod +x "$DIR/bin/sudo" "$DIR/bin/curl"
        OUT="$(cd "$DIR" && env -i PATH="$DIR/bin:$PATH" HOME="$DIR/home" JVM_DIR_OVERRIDE="$DIR/jvm" OPENAI_API_KEY=$FAKE_OPENAI OPENAI_MODEL=mock-legacy \
               OPENAI_BASE_URL=$BASE/kotlin/legacy timeout 300 "$BUGGY" --path "$DIR/proj" --fix "fix all errors" \
               --run-timeout 60 --json-out "$DIR/out/report.json" 2>&1 </dev/null)"
        printf '%s\n' "$OUT" > "$WORK/$1.log"
    }
    jdk_case jdkdl curl-ok
    check jdkdl "apt scheitert (sudo -n), kein Passwort-Versuch ohne Terminal" bash -c "grep -q '^sudo -n' '$DIR/calls.log' && ! grep -q '^sudo apt' '$DIR/calls.log'"
    check jdkdl "Rootless-Download versucht"   grep -q 'adoptium.net/v3/binary/latest/21/' "$DIR/calls.log"
    check jdkdl "[setup] JDK: ~/.cache/buggai/jdk-21" has "[setup] JDK: $DIR/home/.cache/buggai/jdk-21"
    check jdkdl "JAVA_HOME = Download-JDK"      grep -qxF "$DIR/home/.cache/buggai/jdk-21" "$DIR/proj/build/java_home"
    check jdkdl "Build mit -Dorg.gradle.java.home" has "-Dorg.gradle.java.home='$DIR/home/.cache/buggai/jdk-21'"

    jdk_case jdkmiss curl-fail
    check jdkmiss "Download versucht"           grep -q '^curl' "$DIR/calls.log"
    check jdkmiss "env_jdk_missing gemeldet"    has "[UMGEBUNGSPROBLEM] env_jdk_missing"
    check jdkmiss "kein Build mit falschem JDK" test ! -e "$DIR/proj/build/java_home"
    check jdkmiss "kein Fix-Versuch"            bash -c "! grep -q -- '-> fixed' <<<\"\$0\"" "$OUT"
else
    echo "  skip javac/jar fehlen"
fi

echo "== kotlin: Qualitäts-Task (spotbugsMain) scheitert -> kein Fix-Versuch, Wiederholung ohne Task; Build-Datei-Vorschlag wird verworfen"
if command -v javac >/dev/null && command -v jar >/dev/null; then
    # quality_case <name> <scenario> <mit spotbugs-Fehler: 1|0>; setzt DIR/OUT/RC
    quality_case() {
        DIR="$WORK/$1"; mkdir -p "$DIR/out" "$DIR/jvm/java-21-openjdk-test/bin"
        cp "$ROOT/errorchecklist.txt" "$DIR/"; cp -r "$ROOT/tests/fixtures/kotlin_sample" "$DIR/proj"
        printf '#!/bin/sh\n' > "$DIR/jvm/java-21-openjdk-test/bin/java"; chmod +x "$DIR/jvm/java-21-openjdk-test/bin/java"
        if [ "$3" = 1 ]; then
            sed -i 's/val count: Int = "three"/val count: Int = 3/' "$DIR/proj/src/main/kotlin/demo/Main.kt"
            # Ersatz-gradlew: spotbugsMain scheitert, solange der Task nicht per -x ausgeschlossen ist
            sed -i '/^mkdir -p build && echo/a case "$*" in *"-x"*spotbugsMain*) ;; *) echo "> Task :compileKotlin"; echo "> Task :spotbugsMain FAILED"; echo "FAILURE: Build failed with an exception."; echo "* What went wrong:"; echo "Execution failed for task '"'"':spotbugsMain'"'"'."; echo "> SpotBugs rule violations were found. See the report at: file://$PWD/build/reports/spotbugs/main.html"; exit 1;; esac' "$DIR/proj/gradlew"
        fi
        if [ "$3" = 2 ]; then
            # Ersatz-gradlew: Testcontainers-Tests scheitern ohne Docker, der Code kompiliert
            sed -i '/^mkdir -p build && echo/a echo "> Task :compileKotlin"; echo "> Task :compileJava"; echo "> Task :test FAILED"; echo "DemoApplicationTests > initializationError FAILED"; echo "    java.lang.IllegalStateException: Could not find a valid Docker environment. Please see logs and check configuration"; echo "        at org.testcontainers.dockerclient.DockerClientProviderStrategy.test(DockerClientProviderStrategy.java:42)"; echo "FAILURE: Build failed with an exception."; echo "* What went wrong:"; echo "Execution failed for task '"'"':test'"'"'."; echo "> There were failing tests."; exit 1' "$DIR/proj/gradlew"
            sed -i 's/val count: Int = "three"/val count: Int = 3/' "$DIR/proj/src/main/kotlin/demo/Main.kt"
        fi
        if [ "$3" = 3 ] || [ "$3" = 4 ] || [ "$3" = 5 ]; then
            sed -i 's/val count: Int = "three"/val count: Int = 3/' "$DIR/proj/src/main/kotlin/demo/Main.kt"
        fi
        JAVA_STUB="$DIR/jvm/java-21-openjdk-test/bin/java"
        if [ "$3" = 3 ]; then
            # Programm läuft auf einem zu alten JDK: Meldung der JVM
            printf '%s\n' '#!/bin/sh' 'echo "Exception in thread \"main\" java.lang.UnsupportedClassVersionError: demo/MainKt has been compiled by a more recent version of the Java Runtime (class file version 65.0), this version of the Java Runtime only recognizes class file versions up to 61.0"' 'exit 1' > "$JAVA_STUB"
        fi
        if [ "$3" = 4 ]; then
            # vor dem Fix ein gewöhnlicher Absturz, nach dem Fix (Marker "patched" in Main.kt) meldet er eine nicht erreichbare Datenbank
            printf '%s\n' '#!/bin/sh' "if grep -q patched '$DIR/proj/src/main/kotlin/demo/Main.kt'; then echo 'Exception in thread \"main\" java.lang.IllegalStateException: Connection refused'; else echo 'Exception in thread \"main\" java.lang.IllegalStateException: boom'; fi" 'exit 1' > "$JAVA_STUB"
        fi
        if [ "$3" = 5 ]; then
            # kein Code-Fehler: das Programm endet mit Exit 0, im Log steht aber eine nicht erreichbare Datenbank
            printf '%s\n' '#!/bin/sh' 'echo "WARN could not connect to server: Connection refused"' 'exit 0' > "$JAVA_STUB"
        fi
        cp "$DIR/proj/src/main/kotlin/demo/Main.kt" "$DIR/Main.kt.orig"
        cp "$DIR/proj/build.gradle.kts" "$DIR/build.gradle.kts.orig"
        # 4. Argument "pipeline": Debugger/Reviewer/Verifier statt Einzelmodell
        local models="OPENAI_API_KEY=$FAKE_OPENAI OPENAI_MODEL=mock-legacy OPENAI_BASE_URL=$BASE/$2/legacy"
        [ "${4:-}" = pipeline ] && models="$(pipeline_env $2)"
        OUT="$(cd "$DIR" && env -i PATH="$PATH" HOME="$HOME" JVM_DIR_OVERRIDE="$DIR/jvm" $models \
               timeout 300 "$BUGGY" --path "$DIR/proj" --fix "fix all errors" \
               --run-timeout 60 --json-out "$DIR/out/report.json" 2>&1 </dev/null)"
        RC=$?
        printf '%s\n' "$OUT" > "$WORK/$1.log"
    }
    quality_case quality quality 1
    check quality "quality_gate_failure erkannt"  has "- quality_gate_failure"
    check quality "Hinweis mit Task und Report"   has "quality gate failed: :spotbugsMain, Report: $DIR/proj/build/reports/spotbugs/main.html"
    check quality "kein Fix-Versuch"              bash -c "! grep -q '^Attempt ' <<<\"\$0\"" "$OUT"
    check quality "Wiederholung mit -x spotbugsMain" has "-x ':spotbugsMain'"
    check quality "build.gradle.kts unverändert"  cmp -s "$DIR/proj/build.gradle.kts" "$DIR/build.gradle.kts.orig"
    check quality "Build läuft durch (Jar), kein Absturz" bash -c "test -s '$DIR/proj/build/libs/app.jar' && test $RC -eq 0"
    check quality "JSON-Report: quality_gate"     python3 -I -c "import json,sys
r=json.load(open('$DIR/out/report.json'))
sys.exit(0 if r['quality_gate'][0]['tasks']==[':spotbugsMain'] and r['detected_errors']==[] else 1)"

    check quality "KI-Report nur mit analysis_scope, ohne Quellcode" reqs quality "any(r['role']=='report' and r['analysis_scope'] and not r['has_source'] for r in rows)"

    quality_case dockertest dockertest 2
    check dockertest "env_tests_need_docker als Umgebungsproblem" has "[UMGEBUNGSPROBLEM] env_tests_need_docker"
    check dockertest "kein Fix-Versuch"             bash -c "! grep -q '^Attempt ' <<<\"\$0\"" "$OUT"
    check dockertest "kompiliert, Tests brauchen Docker" has "kompiliert, Tests brauchen Docker"
    check dockertest "JSON: build_status"           python3 -I -c "import json,sys
r=json.load(open('$DIR/out/report.json'))
sys.exit(0 if r.get('build_status')=='compiled, tests need Docker' else 1)"
    check dockertest "KI-Report auf Umgebungsproblem beschränkt" reqs dockertest "any(r['role']=='report' and r['analysis_scope'] and not r['has_source'] for r in rows) and not any(r['role']=='debugger' for r in rows)"

    quality_case buildfile buildfile 0
    check buildfile "Vorschlag für build.gradle.kts verworfen" has "Fix für Build-/Konfigurationsdatei build.gradle.kts verworfen"
    check buildfile "build.gradle.kts unverändert"  cmp -s "$DIR/proj/build.gradle.kts" "$DIR/build.gradle.kts.orig"
    check buildfile "kein Versuch verbraucht: Fix im 1. Versuch" bash -c "grep -q '^Attempt 1/' <<<\"\$0\" && ! grep -q '^Attempt 2/' <<<\"\$0\" && grep -q -- '-> fixed' <<<\"\$0\"" "$OUT"
    check buildfile "Main.kt korrigiert"            grep -qF 'val count: Int = 3' "$DIR/proj/src/main/kotlin/demo/Main.kt"

    # Projekt-JDK beim Start: UnsupportedClassVersionError ist ein Umgebungsproblem, kein Fix-Versuch, kein Modellaufruf
    quality_case jdkrun jdkrun 3
    check jdkrun "env_jdk_incompatible erkannt"     has "[UMGEBUNGSPROBLEM] env_jdk_incompatible"
    check jdkrun "Programm lief mit dem Projekt-JDK" has "UnsupportedClassVersionError"
    check jdkrun "kein Fix-Versuch"                 bash -c "! grep -q '^Attempt ' <<<\"\$0\"" "$OUT"
    check jdkrun "0 Debugger-Aufrufe"               reqs jdkrun "not any(r['role']=='debugger' for r in rows)"
    check jdkrun "Quellcode unverändert"            cmp -s "$DIR/proj/src/main/kotlin/demo/Main.kt" "$DIR/Main.kt.orig"

    # Nach einem Fix wird der Fehler zum Umgebungsfehler: zurücksetzen, abbrechen, nichts mehr fragen
    quality_case envafter envafter 4 pipeline
    check envafter "genau 1 Debugger-Aufruf"        reqs envafter "sum(r['role']=='debugger' for r in rows)==1"
    check envafter "Reviewer/Verifier nur für diesen Fix" reqs envafter "sum(r['role']=='reviewer' for r in rows)==1 and sum(r['role']=='verifier' for r in rows)==1"
    check envafter "Umgebung als Ursache gemeldet"  has "env_service_unreachable"
    check envafter "Abschlusstext nennt die Umgebung" has "Die Umgebung ist die Ursache"
    check envafter "nicht 'could not be fixed'"      hasnt "error(s) could not be fixed"
    check envafter "kein Attempt 2"                 hasnt "Attempt 2/"
    check envafter "Änderung zurückgesetzt"         cmp -s "$DIR/proj/src/main/kotlin/demo/Main.kt" "$DIR/Main.kt.orig"

    # Kein Code-Fehler, aber env_service_unreachable: Report ohne Quelltext, klein, mit 0 Fix-Versuchen als Fakt
    quality_case envonly envonly 5
    check envonly "No known errors detected"        has "No known errors detected"
    check envonly "env_service_unreachable gemeldet" has "[UMGEBUNGSPROBLEM] env_service_unreachable"
    check envonly "kein Fix-Versuch"                bash -c "! grep -q '^Attempt ' <<<\"\$0\"" "$OUT"
    check envonly "Report-Request: analysis_scope, ohne Quelltext" reqs envonly "any(r['role']=='report' and r['analysis_scope'] and not r['has_source'] for r in rows)"
    check envonly "Report-Request kleiner als 5000 Zeichen" reqs envonly "all(r['prompt_chars']<5000 for r in rows if r['role']=='report') and any(r['role']=='report' for r in rows)"
    check envonly "fix_attempts = 0 im Report-Request" reqs envonly "any(r['role']=='report' and r['fix_attempts_zero'] for r in rows)"
    check envonly "0 Debugger-Aufrufe"              reqs envonly "not any(r['role']=='debugger' for r in rows)"

    # Agent-Pipeline: der verworfene Build-Datei-Fix darf weder Reviewer noch Verifier erreichen
    quality_case buildfilepipe buildfilepipe 0 pipeline
    check buildfilepipe "Vorschlag für build.gradle.kts verworfen" has "Fix für Build-/Konfigurationsdatei build.gradle.kts verworfen"
    check buildfilepipe "build.gradle.kts unverändert" cmp -s "$DIR/proj/build.gradle.kts" "$DIR/build.gradle.kts.orig"
    check buildfilepipe "Debugger: verworfener Fix + echter Fix = 2 Aufrufe" reqs buildfilepipe "sum(r['role']=='debugger' for r in rows)==2"
    check buildfilepipe "Reviewer nur für den echten Fix (1 Aufruf)" reqs buildfilepipe "sum(r['role']=='reviewer' for r in rows)==1"
    check buildfilepipe "Verifier nur für den echten Fix (1 Aufruf)" reqs buildfilepipe "sum(r['role']=='verifier' for r in rows)==1"
    check buildfilepipe "Main.kt korrigiert"        grep -qF 'val count: Int = 3' "$DIR/proj/src/main/kotlin/demo/Main.kt"
else
    echo "  skip javac/jar fehlen"
fi

echo "== Keys in keinem Log"
check all "keine Fake-Keys in Ausgaben" bash -c "! grep -rqE '$FAKE_GEMINI|$FAKE_CLAUDE|$FAKE_OPENAI' '$WORK'/*.log"

echo
if [ "$FAILS" -eq 0 ]; then echo "Alle Tests bestanden."; else echo "$FAILS Test(s) fehlgeschlagen. Logs: $WORK"; trap 'kill $SERVER_PID 2>/dev/null' EXIT; fi
exit $((FAILS > 0))
