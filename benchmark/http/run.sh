#!/usr/bin/env bash
# Lesma's `http` against Hono on Bun, with wrk (`brew install wrk`), on the routes of
# bun-http-framework-benchmark:
#
#   GET  /                -> "Hi"
#   GET  /id/:id?name=... -> "<id> <name>", with an x-powered-by header
#   POST /json            -> the JSON body, parsed and written again
#
# Each round alternates the two servers, so drift of a busy machine hits both alike.
#
#   benchmark/http/run.sh                      # one event-loop thread / one Bun process each
#   WORKERS=8 benchmark/http/run.sh            # 8 Lesma workers vs 8 Bun processes (reusePort)
#   ROUNDS=5 DURATION=15 CONNECTIONS=256 THREADS=4 LESMA=build/Release/lesma benchmark/http/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."

LESMA=${LESMA:-build/Release/lesma}
[[ -x $LESMA ]] || LESMA=build/Debug/lesma
WORKERS=${WORKERS:-1}
ROUNDS=${ROUNDS:-3}
DURATION=${DURATION:-10}
CONNECTIONS=${CONNECTIONS:-64}
THREADS=${THREADS:-4}
LESMA_PORT=3100
HONO_PORT=3101

command -v wrk >/dev/null || { echo "wrk not found (brew install wrk)" >&2; exit 1; }
command -v bun >/dev/null || { echo "bun not found" >&2; exit 1; }
if [[ ! -d benchmark/http/hono/node_modules/hono ]]; then
  (cd benchmark/http/hono && bun install)
fi

mkdir -p build
"$LESMA" compile --release -o build/http-bench benchmark/http/server.les

pids=()
results=""
cleanup() {
  kill "${pids[@]}" 2>/dev/null || true
  wait 2>/dev/null || true
  [[ -n $results ]] && rm -rf "$results"
}
trap cleanup EXIT

build/http-bench "$LESMA_PORT" "$WORKERS" &
pids+=($!)
for ((i = 0; i < WORKERS; i++)); do
  (cd benchmark/http/hono && exec bun server.ts "$HONO_PORT") &
  pids+=($!)
done

wait_for() { for _ in $(seq 50); do curl -sf "http://127.0.0.1:$1/" >/dev/null && return; sleep 0.1; done; echo "port $1 did not answer" >&2; exit 1; }
wait_for "$LESMA_PORT"
wait_for "$HONO_PORT"

# Both must answer alike before anything is timed.
for port in "$LESMA_PORT" "$HONO_PORT"; do
  [[ $(curl -s "http://127.0.0.1:$port/") == "Hi" ]]
  [[ $(curl -s "http://127.0.0.1:$port/id/7?name=lesma") == "7 lesma" ]]
  [[ $(curl -s -X POST -H 'content-type: application/json' -d '{"a":[1,2]}' "http://127.0.0.1:$port/json") == '{"a":[1,2]}' ]]
done

ROUTES=("GET /" "GET /id/:id" "POST /json")
run_wrk() { # port route-index -> "requests/sec p99-ms"
  local url="http://127.0.0.1:$1" extra=()
  case $2 in
    0) url+="/" ;;
    1) url+="/id/1?name=bun" ;;
    2) url+="/json"; extra=(-s benchmark/http/post-json.lua) ;;
  esac
  wrk -t"$THREADS" -c"$CONNECTIONS" -d"${DURATION}s" --latency ${extra[@]+"${extra[@]}"} "$url" |
    awk '/Requests\/sec/ { rps = $2 } / 99%/ { p = $2; if (p ~ /us$/) { sub(/us$/, "", p); p /= 1000 } else if (p ~ /ms$/) { sub(/ms$/, "", p) } else if (p ~ /s$/) { sub(/s$/, "", p); p *= 1000 } } /Socket errors|Non-2xx/ { err = 1 } END { printf "%.0f %.2f%s\n", rps, p, err ? " ERR" : "" }'
}

echo "workers=$WORKERS rounds=$ROUNDS duration=${DURATION}s connections=$CONNECTIONS wrk-threads=$THREADS"
wrk -t2 -c32 -d2s "http://127.0.0.1:$LESMA_PORT/" >/dev/null # warm-up
wrk -t2 -c32 -d2s "http://127.0.0.1:$HONO_PORT/" >/dev/null
results=$(mktemp -d)
for ((round = 1; round <= ROUNDS; round++)); do
  for r in 0 1 2; do
    if ((round % 2)); then order=(lesma hono); else order=(hono lesma); fi
    for side in "${order[@]}"; do
      port=$([[ $side == lesma ]] && echo "$LESMA_PORT" || echo "$HONO_PORT")
      run_wrk "$port" "$r" >>"$results/$side.$r"
    done
  done
done

printf '\n%-12s %14s %14s %8s %12s %12s\n' route "lesma req/s" "hono req/s" ratio "lesma p99" "hono p99"
for r in 0 1 2; do
  python3 - "${ROUTES[$r]}" "$results/lesma.$r" "$results/hono.$r" <<'PY'
import statistics, sys
route, lesma, hono = sys.argv[1:]
def parse(path):
    runs = [line.split() for line in open(path) if line.strip()]
    return [float(x[0]) for x in runs], [float(x[1]) for x in runs], any(len(x) > 2 for x in runs)
lr, lp, le = parse(lesma)
hr, hp, he = parse(hono)
l, h = statistics.median(lr), statistics.median(hr)
flag = " (socket errors or non-2xx: " + ", ".join(n for n, e in (("lesma", le), ("hono", he)) if e) + ")" if le or he else ""
print(f"{route:<12} {l:>14,.0f} {h:>14,.0f} {l / h:>7.2f}x {statistics.median(lp):>10.2f}ms {statistics.median(hp):>10.2f}ms{flag}")
print(f"{'':<12} {'rounds: ' + ' '.join(f'{x/1000:.0f}k' for x in lr):>29} | {' '.join(f'{x/1000:.0f}k' for x in hr)}")
PY
done
