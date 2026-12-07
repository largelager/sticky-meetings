#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
unset BIND_IP MEETINGS_PORT UPLOAD_TOKEN DASHBOARD_PASSWORD WHISPER_MODEL OLLAMA_MODEL MEETINGS_DATA OLLAMA_DATA
if docker compose version >/dev/null 2>&1; then
    exec docker compose -p sticky-meetings --env-file .env "$@"
fi
exec .tools/docker-compose -p sticky-meetings --env-file .env "$@"
