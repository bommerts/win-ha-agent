#!/usr/bin/env bash
set -euo pipefail

# Uninstaller for win-ha-agent Home Assistant package.

CONFIG_DIR="${1:-/config}"
if [[ ! -d "$CONFIG_DIR" ]] && [[ -d "/homeassistant" ]]; then
  CONFIG_DIR="/homeassistant"
fi

PKG_FILE="${CONFIG_DIR}/packages/mc_control.yaml"
SECRETS_FILE="${CONFIG_DIR}/secrets.yaml"

if [[ -f "$PKG_FILE" ]]; then
  rm -f "$PKG_FILE"
  echo "Removed ${PKG_FILE}"
else
  echo "Package not found at ${PKG_FILE}"
fi

if [[ -f "$SECRETS_FILE" ]] && grep -q '^[[:space:]]*mc_agent_authorization:' "$SECRETS_FILE"; then
  cp "$SECRETS_FILE" "${SECRETS_FILE}.bak.$(date +%Y%m%d%H%M%S)"
  TMP_SECRETS="$(mktemp)"
  grep -v '^[[:space:]]*mc_agent_authorization:' "$SECRETS_FILE" > "$TMP_SECRETS" || true
  mv "$TMP_SECRETS" "$SECRETS_FILE"
  echo "Removed mc_agent_authorization from ${SECRETS_FILE}"
fi

if command -v ha >/dev/null 2>&1; then
  if [[ -z "${SUPERVISOR_TOKEN:-}" ]] && [[ -r /run/s6/container_environment/SUPERVISOR_TOKEN ]]; then
    export SUPERVISOR_TOKEN="$(cat /run/s6/container_environment/SUPERVISOR_TOKEN)"
  fi
  if [[ -n "${SUPERVISOR_TOKEN:-}" ]]; then
    echo "Running Home Assistant configuration check..."
    ha core check
  fi
fi

echo "Uninstall complete. Restart Home Assistant Core to remove the old entities."
