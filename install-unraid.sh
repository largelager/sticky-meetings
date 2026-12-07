#!/usr/bin/env bash
set -Eeuo pipefail

fail() {
    printf 'Sticky Meetings installer: %s\n' "$*" >&2
    exit 1
}

usage() {
    cat <<'HELP'
Usage: bash install-unraid.sh [--lan-ip ADDRESS] [--port PORT] [--install-dir PATH]

Installs Sticky Meetings and Ollama on Unraid. By default the service binds
to the IPv4 address of the default network route, on port 8765, and stores
files in /mnt/user/appdata/sticky-meetings. First run downloads both AI models.
For an existing installation, settings and credentials come from its .env.
Stop both services with: cd INSTALL_DIR && bash ./compose-unraid.sh stop
HELP
}

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
install_dir=/mnt/user/appdata/sticky-meetings
lan_ip=
port=8765
port_set=false
while (($#)); do
    case $1 in
        -h|--help) usage; exit 0 ;;
        --lan-ip|--port|--install-dir)
            (($# >= 2)) || fail "$1 requires a value."
            case $1 in
                --lan-ip) lan_ip=$2 ;;
                --port) port=$2; port_set=true ;;
                --install-dir) install_dir=$2 ;;
            esac
            shift 2 ;;
        *) fail "Unknown option $1. Run with --help." ;;
    esac
done

[[ $install_dir == /* && $install_dir != / ]] || fail "Use an absolute install directory other than /."
[[ $port =~ ^[0-9]{1,5}$ ]] && ((10#$port >= 1 && 10#$port <= 65535)) || fail "Port must be from 1 to 65535."
port=$((10#$port))
command -v docker >/dev/null || fail "Docker is missing. Enable Docker in Unraid Settings."
docker info >/dev/null 2>&1 || fail "Docker is installed but its daemon is unavailable. Start Docker in Unraid Settings."
if [[ ! -e /var/log/plugins/nvidia-driver.plg && ! -f /boot/config/plugins/nvidia-driver.plg ]]; then
    fail "The Unraid NVIDIA Driver plugin is missing. Install Nvidia-Driver from Unraid Apps."
fi
command -v nvidia-smi >/dev/null && nvidia-smi -L || fail "The NVIDIA plugin is present but the host cannot access an NVIDIA GPU. Check the plugin and VM passthrough settings."
for command in curl openssl sha256sum ip flock; do
    command -v "$command" >/dev/null || fail "Required Unraid utility is missing: $command"
done
for file in compose.yaml server/Dockerfile server/app.py server/pipeline.py compose-unraid.sh; do
    [[ -f $source_dir/$file ]] || fail "Missing $file. Run the installer from the extracted project folder."
done

umask 077
mkdir -p -- "$install_dir"
install_dir=$(cd -- "$install_dir" && pwd -P)
cd -- "$install_dir"
exec 9>.install.lock
flock -n 9 || fail "Another installer is running in $install_dir."
tmp_dir=$(mktemp -d "$install_dir/.setup.XXXXXXXX")
trap 'rm -rf -- "$tmp_dir"' EXIT
trap 'printf "Installation stopped on line %s. Fix the error above, then rerun the installer.\n" "$LINENO" >&2' ERR

# Resolve Compose variables from .env, even if the caller exports these names.
unset BIND_IP MEETINGS_PORT UPLOAD_TOKEN DASHBOARD_PASSWORD WHISPER_MODEL OLLAMA_MODEL MEETINGS_DATA OLLAMA_DATA

if [[ ! -e .env ]]; then
    if [[ -z $lan_ip ]]; then
        lan_ip=$(ip -4 route get 1.1.1.1 | awk '/ src / {for(i=1;i<NF;i++) if($i=="src") { print $(i+1); exit }}' || true)
    fi
    if [[ ! $lan_ip =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ || $lan_ip == 0.0.0.0 ]]; then
        fail "Could not determine a LAN address. Rerun with --lan-ip and your Unraid IPv4 address."
    fi
    if ! ip -4 -o addr show | awk '{split($4,parts,"/");print parts[1]}' | grep -Fx "$lan_ip" >/dev/null; then
        fail "$lan_ip is not assigned to an interface on this server."
    fi
    upload_token=$(openssl rand -hex 32)
    dashboard_password=$(openssl rand -hex 32)
    printf 'BIND_IP=%s\nMEETINGS_PORT=%s\nUPLOAD_TOKEN=%s\nDASHBOARD_PASSWORD=%s\nWHISPER_MODEL=small\nOLLAMA_MODEL=qwen2.5:3b\n' \
        "$lan_ip" "$port" "$upload_token" "$dashboard_password" > "$tmp_dir/env"
    mv -- "$tmp_dir/env" .env
elif [[ -n $lan_ip || $port_set == true ]]; then
    fail "This installation already has a .env. Edit BIND_IP or MEETINGS_PORT there and rerun without network options."
fi
chmod 600 .env

if ! docker compose version >/dev/null 2>&1 && [[ ! -x .tools/docker-compose ]]; then
    [[ $(uname -m) == x86_64 ]] || fail "Install Docker Compose for this host architecture and rerun."
    printf 'Installing Docker Compose locally for Sticky Meetings...\n'
    curl --fail --location --silent --show-error --retry 3 \
        https://github.com/docker/compose/releases/download/v2.40.3/docker-compose-linux-x86_64 \
        --output "$tmp_dir/docker-compose"
    printf '%s  %s\n' dba9d98e1ba5bfe11d88c99b9bd32fc4a0624a30fafe68eea34d61a3e42fd372 \
        "$tmp_dir/docker-compose" | sha256sum -c
    mkdir -p .tools
    install -m 700 "$tmp_dir/docker-compose" .tools/docker-compose
fi

if [[ $source_dir != "$install_dir" ]]; then
    mkdir -p server
    for file in compose.yaml compose-unraid.sh server/Dockerfile server/app.py server/pipeline.py; do
        install -m 600 "$source_dir/$file" "$file"
    done
fi
compose() { bash ./compose-unraid.sh "$@"; }

printf 'Starting Sticky Meetings and Ollama...\n'
compose config --quiet
compose up -d --build --wait --wait-timeout 120 || fail "The stack failed to start. Check Docker's error above, particularly GPU runtime availability or a port conflict."
dashboard_url="http://$(compose port meetings 8765)"
ready=false
for ((attempt=0; attempt<30; attempt++)); do
    if curl -fsS --max-time 2 "$dashboard_url/health" >/dev/null 2>&1 &&
       compose exec -T ollama ollama list >/dev/null 2>&1; then
        ready=true
        break
    fi
    sleep 2
done
[[ $ready == true ]] || fail "The services did not become ready. Run bash $install_dir/compose-unraid.sh logs."
for service in meetings ollama; do
    compose exec -T "$service" nvidia-smi -L || fail "The $service container cannot see an NVIDIA GPU."
done

printf 'Downloading the Ollama model...\n'
ollama_model=$(compose exec -T meetings printenv OLLAMA_MODEL)
compose exec -T ollama ollama pull "$ollama_model"

printf 'Downloading the Whisper model and checking CUDA inference support...\n'
compose exec -T meetings python3 -c '
import os
from faster_whisper import WhisperModel
WhisperModel(os.environ.get("WHISPER_MODEL", "small"), device="cuda", compute_type="int8_float16")
' || fail "Whisper could not load on CUDA. Check the GPU, available VRAM, and access to Hugging Face."

config_file=sticky-meetings.conf
if [[ ! -e $config_file ]]; then
    token=$(compose exec -T meetings printenv UPLOAD_TOKEN)
    printf 'WIFI_SSID=\nWIFI_PASSWORD=\nSERVER_URL=%s\nUPLOAD_TOKEN=%s\n' "$dashboard_url" "$token" > "$tmp_dir/sticky-config"
    mv -- "$tmp_dir/sticky-config" "$config_file"
else
    printf 'Kept the existing Sticky configuration. Update SERVER_URL or UPLOAD_TOKEN there if you changed them.\n'
fi
chmod 600 "$config_file"

printf '\nSticky Meetings is ready.\nDashboard: %s\nUsername: meetings\nPassword: see DASHBOARD_PASSWORD in %s/.env\n' \
    "$dashboard_url" "$install_dir"
printf 'Sticky setup: copy %s/%s to your microSD card and add your Wi-Fi details.\n' \
    "$install_dir" "$config_file"
