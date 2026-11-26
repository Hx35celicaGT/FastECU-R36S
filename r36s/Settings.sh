#!/bin/bash
# FastECU-R36S: Ports menu "Settings" - volume, screen brightness, menu music, pointer speed,
# time zone, CPU limit, device info. Tune Manager's Settings screen, run through TuneManager.sh
# (menu stopped while it is open). Lives in the ports folder next to TuneManager.sh.
exec /bin/bash "$(cd "$(dirname "$0")" && pwd)/TuneManager.sh" settings
