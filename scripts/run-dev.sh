#!/bin/bash
set -euo pipefail

project_dir=$(cd "$(dirname "$0")/.." && pwd)
cd "$project_dir"
action="${1:-start}"
if [[ "$action" == --skip-build ]]; then action=start; skip_build=true; else skip_build=false; fi
if [[ "${2:-}" == --skip-build ]]; then skip_build=true; fi
server_binary="$project_dir/build/server/sotto-server"
state_dir="$project_dir/.local"
pid_file="$state_dir/server.pid"
log_file="$state_dir/server.log"
# Optional per-machine settings in .local/server.env (git-ignored), e.g. for a
# LAN listener that survives login autostart. Plain KEY=value lines; only the
# keys below are read, and variables already set in the environment win.
if [[ -f "$state_dir/server.env" ]]; then
    while IFS='=' read -r key value; do
        case "$key" in
            SOTTO_SERVER_HOST | SOTTO_SERVER_PORT | SOTTO_SERVER_TOKEN_FILE)
                [[ -n "${!key:-}" ]] || export "$key=$value" ;;
        esac
    done < "$state_dir/server.env"
fi
server_port="${SOTTO_SERVER_PORT:-8391}"
# Nonloopback hosts (e.g. a LAN IP for the Windows client) also need SOTTO_SERVER_TOKEN_FILE.
# status/stop/start must use the same SOTTO_SERVER_HOST as the running server.
server_host="${SOTTO_SERVER_HOST:-127.0.0.1}"
health_host="$server_host"
[[ "$health_host" == 0.0.0.0 ]] && health_host=127.0.0.1
client_dir="$state_dir/client"
mkdir -p "$state_dir"
chmod 700 "$state_dir"

launch_linux_client() {
    local client_dir="$project_dir/apps/linux-client"
    if [[ "$skip_build" != true || ! -f "$client_dir/dist/main/main.js" ]]; then
        bun run build:linux-client > /dev/null
    fi
    # The Wayland shortcut portal identifies the client by this .desktop entry.
    bun run --cwd "$client_dir" install-desktop > /dev/null
    if [[ "$server_port" != 8391 ]]; then
        printf 'Set the client endpoint to http://127.0.0.1:%s.\n' "$server_port"
    fi
    # Detached so closing this terminal leaves the client running, like `open` on macOS.
    (cd "$client_dir" && nohup bun run start >> "$state_dir/client.log" 2>&1 < /dev/null &)
    printf 'Client log: %s\n' "$state_dir/client.log"
}

launch_client() {
    if [[ "$(uname -s)" == Linux ]]; then launch_linux_client; return; fi
    [[ "$(uname -s)" == Darwin ]] || return 0
    local client_app="$project_dir/build/Sotto Dev.app"
    if [[ ! -x "$client_app/Contents/MacOS/Sotto" ]]; then
        printf 'Build the client with scripts/build-dev-app.sh; the server remains running.\n' >&2
        return 1
    fi
    mkdir -p "$client_dir"
    chmod 700 "$client_dir"
    # LaunchServices does not inherit the shell environment. Pass only the
    # workspace preference root and the local endpoint; credentials use Keychain.
    open --env "SOTTO_CLIENT_DATA_DIR=$client_dir" \
        --env "SOTTO_SERVER_URL=http://127.0.0.1:$server_port" "$client_app"
}

server_pid=""
recorded_port=""
recorded_extra=""
server_command=""

valid_port() {
    [[ "$1" =~ ^[0-9]{1,5}$ ]] && ((10#$1 >= 1 && 10#$1 <= 65535))
}

is_running() {
    [[ -f "$pid_file" ]] || return 1
    read -r server_pid recorded_port recorded_extra < "$pid_file" || return 1
    [[ "$server_pid" =~ ^[0-9]+$ && "$server_pid" -gt 1 ]] || return 1
    kill -0 "$server_pid" 2>/dev/null || return 1
    # A stale PID file must never target an unrelated process.
    server_command="$(ps -p "$server_pid" -o command=)" || return 1
    case "$server_command" in
        "$server_binary "*) return 0 ;;
        *) return 1 ;;
    esac
}

use_running_port() {
    # The launch prefix also recovers the endpoint from older PID-only records.
    # Check it against the record so stale or damaged state cannot select a
    # different server for a health check or client launch.
    local arguments="${server_command#"$server_binary "}"
    local port_pattern='^--host [0-9a-fA-F.:]+ --port ([0-9]{1,5})( |$)'
    if [[ "$arguments" =~ $port_pattern ]]; then
        local running_port="${BASH_REMATCH[1]}"
        if valid_port "$running_port" && [[ -z "$recorded_extra" ]] && \
            { [[ -z "$recorded_port" ]] || \
              { valid_port "$recorded_port" && ((10#$recorded_port == 10#$running_port)); }; }; then
            server_port="$((10#$running_port))"
            return 0
        fi
    fi
    printf 'Cannot verify the running dev server port (PID %s). Check %s and its launch arguments.\n' "$server_pid" "$pid_file" >&2
    return 1
}

stop_server() {
    if ! is_running; then
        rm -f "$pid_file"
        printf 'The dev server is stopped.\n'
        return
    fi
    kill -TERM "$server_pid"
    for ((attempt = 0; attempt < 50; attempt++)); do
        if ! kill -0 "$server_pid" 2>/dev/null; then break; fi
        sleep 0.1
    done
    if is_running; then
        printf 'The dev server is still stopping (PID %s). See %s.\n' "$server_pid" "$log_file" >&2
        return 1
    fi
    rm -f "$pid_file"
    printf 'Stopped the dev server.\n'
}

case "$action" in
    stop) stop_server; exit 0 ;;
    status)
        if is_running; then
            use_running_port
            printf 'Dev server PID %s: http://%s:%s\n' "$server_pid" "$health_host" "$server_port"
            curl --fail --silent --show-error --max-time 3 "http://$health_host:$server_port/v1/health"
            printf '\n'
        else
            printf 'The dev server is stopped.\n'
        fi
        exit 0 ;;
    restart) stop_server ;;
    start) ;;
    *) printf 'Usage: %s [start|stop|status|restart] [--skip-build]\n' "$0" >&2; exit 2 ;;
esac

if is_running; then
    use_running_port
    printf 'Dev server already running: http://%s:%s (PID %s).\n' "$health_host" "$server_port" "$server_pid"
    launch_client
    exit 0
fi
rm -f "$pid_file"
if ! valid_port "$server_port"; then
    printf 'SOTTO_SERVER_PORT must be an integer from 1 to 65535.\n' >&2
    exit 1
fi
server_port="$((10#$server_port))"
if [[ "$skip_build" != true ]]; then
    ./scripts/build-server.sh
    if [[ "$(uname -s)" == Darwin ]]; then ./scripts/build-dev-app.sh; fi
fi
if [[ "$(uname -s)" == Linux ]] && ! command -v bun > /dev/null; then
    printf 'Bun is required to run the Linux client.\n' >&2
    exit 1
fi
if [[ ! -x "$server_binary" ]]; then
    printf 'Build the server first with scripts/build-server.sh.\n' >&2
    exit 1
fi

speech_model="${SOTTO_SPEECH_MODEL:-}"
proof_model="${SOTTO_TEXT_MODEL:-}"
if [[ "$(uname -s)" == Darwin ]]; then
    # Reuse model weights only. User recordings, preferences, and credentials
    # are never imported from the installed app.
    speech_model="${speech_model:-$HOME/Library/Application Support/Murmur/Models/parakeet-unified-en-0.6b-Q8_0.gguf}"
    proof_model="${proof_model:-$HOME/.murmur/models/Qwen3-4B-Instruct-2507-MLX-4bit}"
else
    # Linux: weights installed by scripts/setup-linux-server.sh.
    speech_model="${speech_model:-$state_dir/models/parakeet-unified-en-0.6b-Q8_0.gguf}"
    proof_model="${proof_model:-$state_dir/models/Qwen3-4B-Instruct-2507-Q4_K_M.gguf}"
fi
if [[ ! -f "$speech_model" || ! -e "$proof_model" ]]; then
    printf 'Set SOTTO_SPEECH_MODEL and SOTTO_TEXT_MODEL to installed speech and Qwen weights.\n' >&2
    if [[ "$(uname -s)" == Linux ]]; then printf 'On Linux, run scripts/setup-linux-server.sh first.\n' >&2; fi
    exit 1
fi
server_args=(--host "$server_host" --port "$server_port" --dev
    --data-dir "${SOTTO_SERVER_DATA_DIR:-$state_dir/server}"
    --speech-helper "${SOTTO_ENGINE_PATH:-$project_dir/build/server/helpers/sotto-engine}"
    --speech-model "$speech_model"
    --vad-model "${SOTTO_VAD_PATH:-$project_dir/build/server/resources/silero-vad.bin}"
    --proof-helper "${SOTTO_TEXT_ENGINE_PATH:-$project_dir/build/server/helpers/sotto-text-engine}"
    --proof-model "$proof_model")
if [[ -n "${SOTTO_SERVER_TOKEN_FILE:-}" ]]; then server_args+=(--token-file "$SOTTO_SERVER_TOKEN_FILE"); fi
umask 077
nohup "$server_binary" "${server_args[@]}" >> "$log_file" 2>&1 < /dev/null &
server_pid=$!
printf '%s %s\n' "$server_pid" "$server_port" > "$pid_file"
for ((attempt = 0; attempt < 100; attempt++)); do
    if ! kill -0 "$server_pid" 2>/dev/null; then
        rm -f "$pid_file"
        printf 'The dev server exited during startup. See %s.\n' "$log_file" >&2
        exit 1
    fi
    if curl --fail --silent --max-time 1 "http://$health_host:$server_port/v1/health" > /dev/null; then
        printf 'Dev server: http://%s:%s (PID %s)\nLog: %s\n' "$health_host" "$server_port" "$server_pid" "$log_file"
        launch_client
        exit 0
    fi
    sleep 0.1
done
printf 'The dev server is starting slowly. See %s; use scripts/run-dev.sh status to check it.\n' "$log_file" >&2
exit 1
