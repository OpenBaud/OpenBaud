#!/bin/sh
# gw-agent-button-entry-v1
# Keep rc.local compatible. Exit after the hardware loop takes ownership.
exec /usr/local/gw-agent/gw-agent --button-fallback
