#!/usr/bin/env python3
"""Patch /System/Library/xpc/launchd.plist for d2s:
1. Add com.d2s.commcenter (/usr/local/bin/d2s-commcenter) claiming com.apple.commcenter.coretelephony.xpc and com.apple.commcenter.xpc.
2. Add MESA_DISK_CACHE_SINGLE_FILE=1 and CA_HEARTBEAT_RATE=60 to com.apple.backboardd.
"""
import plistlib
import sys

def main():
    if len(sys.argv) != 3:
        sys.exit(f"usage: {sys.argv[0]} IN.plist OUT.plist")
    with open(sys.argv[1], "rb") as f:
        d = plistlib.load(f)

    ld = d.setdefault("LaunchDaemons", {})
    # Remove fairplayd.H2 (crash-loops every 10s without FairPlay HW and stalls
    # mach_msg callers such as Settings -> General -> iPhone Storage forever).
    ld.pop("/System/Library/LaunchDaemons/com.apple.fairplayd.H2.plist", None)
    ld.pop("/System/Library/LaunchDaemons/com.apple.fairplaydeviceidentityd.plist", None)
    # Remove WirelessRadioManager (stalls Wi-Fi UI / waits on absent baseband QMI),
    # real CommCenter daemons (replaced by com.d2s.commcenter), and dasd (infinite
    # backwards timeline loop pegs coreduetd/biomed at ~105% CPU and overheats).
    ld.pop("/System/Library/LaunchDaemons/com.apple.WirelessRadioManager.plist", None)
    ld.pop("/System/Library/LaunchDaemons/com.apple.dasd.plist", None)
    ld.pop("/System/Library/LaunchDaemons/com.apple.CommCenter.plist", None)
    ld.pop("/System/Library/LaunchDaemons/com.apple.CommCenter-noncellular.plist", None)
    cc_key = "/System/Library/LaunchDaemons/com.d2s.commcenter.plist"
    ld[cc_key] = {
        "Label": "com.d2s.commcenter",
        "ProgramArguments": ["/usr/local/bin/d2s-commcenter"],
        "MachServices": {
            "com.apple.commcenter.coretelephony.xpc": True,
            "com.apple.commcenter.xpc": True,
            "com.apple.commcenter.cupolicy.xpc": True,
            "com.apple.commcenter.atcs.xpc": True,
            "com.apple.commcenter.ari.rt.xpc": True,
            "com.apple.CellularPlanDaemon.xpc": True,
            "com.apple.aps.CommCenter": True,
            "com.apple.basebandd.xpc": True,
            "com.apple.commcenter.carrierspace.xpc": True,
            "com.apple.commcenter.mobile-helper-cbupdateservice": True,
            "com.apple.ipTelephony": True,
        },
        "POSIXSpawnType": "Interactive",
        "RunAtLoad": True,
        "KeepAlive": True,
        "UserName": "root",
        "StandardOutPath": "/var/tmp/d2s-commcenter.log",
        "StandardErrorPath": "/var/tmp/d2s-commcenter.log",
    }

    with open(sys.argv[2], "wb") as f:
        plistlib.dump(d, f, fmt=plistlib.FMT_BINARY)
    print("Patched", sys.argv[2], "LaunchDaemons:", len(ld))

if __name__ == "__main__":
    main()
