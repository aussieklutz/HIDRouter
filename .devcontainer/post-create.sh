#!/usr/bin/env bash
# One-time setup inside the dev container: Python tooling and the PlatformIO
# packages each firmware project needs (cached in the hidrouter-platformio volume).
set -euo pipefail

sudo chown -R vscode:vscode /home/vscode/.platformio /home/vscode/go 2>/dev/null || true

pip install --user -r requirements.txt
pip install --user -e .

for project in router harness receiver; do
    echo "== fetching PlatformIO packages for firmware/$project"
    pio pkg install -d "firmware/$project"
done

(cd tools/hidrouter-ui && go mod download)

cat <<'EOF'

Ready. Try:
  bash tests/host/run.sh                 # router_core unit tests
  pio run -d firmware/router             # router firmware
  pio run -d firmware/receiver           # receiver firmware
  (cd tools/hidrouter-ui && go build .)  # slot manager
EOF
