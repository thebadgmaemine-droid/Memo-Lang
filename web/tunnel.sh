#!/usr/bin/env bash
# Share the MemoLang playground through a temporary Cloudflare Quick Tunnel,
# behind a password.
#
#   web/tunnel.sh                      # random password, port 8080
#   MEMOLANG_PLAYGROUND_PASSWORD=... PORT=9000 web/tunnel.sh
#
# Prints a https://<words>.trycloudflare.com link and the password. Ctrl+C
# stops both the tunnel and the server; the link dies with them. No
# Cloudflare account needed. Needs `cloudflared` on PATH (or CLOUDFLARED=...).
#
# Anyone with the link AND the password can run MemoLang code on this
# machine as your user. Share both only with people you trust.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
port="${PORT:-8080}"
cloudflared="${CLOUDFLARED:-$(command -v cloudflared || echo "$HOME/.local/bin/cloudflared")}"
if [[ ! -x "$cloudflared" ]]; then
  echo "cloudflared not found. Install it, e.g.:" >&2
  echo "  curl -fsSL -o ~/.local/bin/cloudflared https://github.com/cloudflare/cloudflared/releases/latest/download/cloudflared-linux-amd64 && chmod +x ~/.local/bin/cloudflared" >&2
  exit 1
fi

password="${MEMOLANG_PLAYGROUND_PASSWORD:-$(python3 -c 'import secrets; print(secrets.token_urlsafe(12))')}"
log="$(mktemp -t memolang-tunnel.XXXXXX)"
cleanup() { kill "${server_pid:-}" "${tunnel_pid:-}" 2>/dev/null || true; rm -f "$log"; }
trap cleanup EXIT INT TERM

MEMOLANG_PLAYGROUND_PASSWORD="$password" python3 "$here/server.py" --port "$port" &
server_pid=$!

# --no-autoupdate: a quick tunnel shouldn't replace its own binary.
"$cloudflared" tunnel --no-autoupdate --url "http://127.0.0.1:$port" >"$log" 2>&1 &
tunnel_pid=$!

url=""
for _ in $(seq 1 60); do
  url="$(grep -oE 'https://[a-z0-9-]+\.trycloudflare\.com' "$log" | head -1 || true)"
  [[ -n "$url" ]] && break
  if ! kill -0 "$tunnel_pid" 2>/dev/null; then
    echo "cloudflared exited:" >&2; cat "$log" >&2; exit 1
  fi
  sleep 0.5
done
if [[ -z "$url" ]]; then
  echo "No tunnel URL after 30 s. cloudflared said:" >&2; cat "$log" >&2; exit 1
fi

echo
echo "  Playground:  $url"
echo "  Password:    $password"
echo
echo "  Ctrl+C stops the tunnel and the server."
wait "$tunnel_pid"
