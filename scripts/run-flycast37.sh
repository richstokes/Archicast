#!/bin/bash
# Launch the RISC OS 3.71 CDI in Flycast. scripts/stop-flycast.sh stops it, as for 3.11.
exec "$(dirname -- "$0")/run-flycast.sh" "$(cd -- "$(dirname -- "$0")/.." && pwd)/dist/Archicast-371.cdi"
