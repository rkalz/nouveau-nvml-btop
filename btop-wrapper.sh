#!/bin/sh
export LD_LIBRARY_PATH="/usr/local/lib/nouveau-nvml${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec /usr/bin/btop "$@"
