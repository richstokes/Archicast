#!/bin/bash
# Launch the RISC OS 3.70 or 3.71 CDI in Flycast: scripts/run-flycast37.sh [370|371]
# scripts/stop-flycast.sh stops it, as for 3.11.
exec "$(dirname -- "$0")/run-flycast.sh" "$(cd -- "$(dirname -- "$0")/.." && pwd)/dist/Archicast-${1:-370}.cdi"
