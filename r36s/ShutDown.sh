#!/bin/bash
# FastECU-R36S: Ports menu "Shut Down" - asks first (A / Y = shut down, B = cancel), saves back a
# USB transfer that is still on, then powers off properly. Run through TuneManager.sh.
# Lives in the ports folder next to TuneManager.sh.
exec /bin/bash "$(cd "$(dirname "$0")" && pwd)/TuneManager.sh" shutdown
