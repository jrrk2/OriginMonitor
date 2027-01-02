#!/usr/bin/env python3
"""Probe the horizon: how low can the telescope see in a range of azimuths?

    tools/horizon_probe.py [--az 160:210:10] [--alts 16,14,12,10] [--exposure 8] [--port 8765]

For each azimuth, slews the tube (alt-az, the daemon's goto_altaz) from the highest altitude down, takes one frame at each
and counts its stars. An altitude is open when the frame has at least --keep (default 40%) of the stars the highest
altitude had at that azimuth, and at least --min-stars. A building or tree cuts the count to a few stars; haze low down
thins it gradually, so the ratio is a guide and the pictures are kept to look at.

Needs the telescope idle (no unattended run holding it) and a dark-enough sky (Sun below about -12 deg).
Writes <data dir>/horizon_probe_<UTC date>.json with every frame and a suggested horizon point per azimuth; it does
not change tools/horizon.json.
"""
import argparse, json, os, socket, sys, time
from datetime import datetime, timezone

DATA = os.environ.get('ORIGIN_DATA_DIR', '/mnt/fits-backup/claude')


def call(port, cmd, args, timeout):
    s = socket.create_connection(('127.0.0.1', port), timeout)
    s.settimeout(timeout)
    s.sendall((json.dumps(dict(cmd=cmd, **args)) + '\n').encode())
    buf = b''
    while not buf.endswith(b'\n'):
        chunk = s.recv(65536)
        if not chunk: break
        buf += chunk
    s.close()
    return json.loads(buf or b'{}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--az', default='160:210:10', help='first:last:step, deg')
    ap.add_argument('--alts', default='16,14,12,10', help='altitudes to try, highest first, deg')
    ap.add_argument('--exposure', type=float, default=8.0); ap.add_argument('--iso', type=int, default=800)
    ap.add_argument('--keep', type=float, default=0.4); ap.add_argument('--min-stars', type=int, default=15)
    ap.add_argument('--port', type=int, default=8765)
    a = ap.parse_args()
    a0, a1, st = (float(x) for x in a.az.split(':'))
    azs = [a0 + i * st for i in range(int(round((a1 - a0) / st)) + 1)]
    alts = sorted((float(x) for x in a.alts.split(',')), reverse=True)
    if not call(a.port, 'status', {}, 10).get('connected'):
        sys.exit('the daemon is not connected to the telescope')
    call(a.port, 'monitor', {'auto_stack': False}, 10); call(a.port, 'target', {'name': 'horizon_probe'}, 10)
    frames, horizon = [], []
    for az in azs:
        top = None; lowest_open = None
        for alt in alts:
            g = call(a.port, 'goto_altaz', {'alt_deg': alt, 'az_deg': az % 360, 'wait': True, 'timeout': 120}, 150)
            rec = dict(az=az, alt=alt, time=datetime.now(timezone.utc).isoformat(timespec='seconds'))
            if not g.get('ok'):
                rec['error'] = 'goto_altaz: ' + str(g.get('error')); frames.append(rec); print(rec, flush=True); continue
            f = call(a.port, 'snapshot', {'exposure': a.exposure, 'iso': a.iso, 'timeout': int(a.exposure) + 40}, a.exposure + 60)
            path = f.get('path', '')
            if not f.get('ok') or not path.lower().endswith('.fits'):
                rec['error'] = 'snapshot: ' + str(f.get('error') or path); frames.append(rec); print(rec, flush=True); continue
            fs = call(a.port, 'frame_stats', {'file': path, 'exposure': a.exposure}, 60)
            rec.update(file=path, stars=fs.get('stars'), median_adu=fs.get('median_adu'), sky_rate=fs.get('sky_rate_adu_per_s'))
            stars = rec['stars'] or 0
            if top is None: top = max(stars, 1)
            rec['ratio_to_top'] = round(stars / top, 2)
            rec['open'] = stars >= a.min_stars and stars >= a.keep * top
            if rec['open'] and (lowest_open is None or alt < lowest_open): lowest_open = alt
            frames.append(rec); print(rec, flush=True)
            if not rec['open']: break                       # lower still is behind the same obstruction
        horizon.append(dict(az=az, lowest_open_alt=lowest_open, stars_at_top=top))
    call(a.port, 'target', {'name': 'auto'}, 10)
    out = dict(time=datetime.now(timezone.utc).isoformat(timespec='seconds'), exposure_s=a.exposure, iso=a.iso,
               keep=a.keep, min_stars=a.min_stars, horizon=horizon, frames=frames)
    p = os.path.join(DATA, 'horizon_probe_%s.json' % datetime.now(timezone.utc).strftime('%Y%m%d'))
    json.dump(out, open(p, 'w'), indent=1)
    print(json.dumps(dict(file=p, horizon=horizon)))


if __name__ == '__main__':
    main()
