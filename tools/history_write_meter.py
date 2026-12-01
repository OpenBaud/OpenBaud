#!/usr/bin/env python3
"""Physical write meter for docs/91 §9.3 / §13 step 4: eMMC sectors and write
requests (/sys/block/<dev>/stat fields 5 and 7) over a fixed window. This
kernel has no per-process IO accounting, so keep other writers quiet while
measuring. Read-only; prints one JSON line.
usage: history_write_meter.py SECONDS [label] [device]"""
import json, sys, time

def stat(dev):
    f = open('/sys/block/%s/stat' % dev).read().split()
    return int(f[4]), int(f[6])   # write requests completed, sectors written

def main():
    seconds = float(sys.argv[1]); label = sys.argv[2] if len(sys.argv) > 2 else ''; dev = sys.argv[3] if len(sys.argv) > 3 else 'mmcblk0'
    (r0, s0), t0 = stat(dev), time.time()
    time.sleep(seconds)
    (r1, s1), t1 = stat(dev), time.time()
    span = t1 - t0; disk = (s1 - s0) * 512
    print(json.dumps(dict(label=label, device=dev, seconds=round(span, 1), diskBytes=disk,
                          diskMiBPerDay=round(disk / span * 86400 / 2**20, 1), writeRequests=r1 - r0,
                          writeRequestsPerSecond=round((r1 - r0) / span, 2), startedAt=round(t0))), flush=True)

if __name__ == '__main__':
    main()
