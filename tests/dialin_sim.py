#!/usr/bin/env python3
"""Load simulator for Modbus RTU dial-in (docs/94 §8): many DTUs register with a gateway and answer its
reads as meters. Reports how punctually each meter is polled, the request rate, and how long a mass
reconnect takes after every connection drops at once.
usage: python3 dialin_sim.py --host 192.168.0.159 --port 18502 --devices 2000 --duration 300
       [--prefix S --reglen 8] [--poll 10] [--rtt 0] [--bad 0.05] [--outage-at 120 --outage 30]"""
import argparse, asyncio, json, random, struct, sys, time

ACK = bytes.fromhex('52 41 01 00 41 18')
def crc(b):
    c = 0xFFFF
    for x in b:
        c ^= x
        for _ in range(8): c = (c >> 1) ^ 0xA001 if c & 1 else c >> 1
    return c
def rtu(b): c = crc(b); return bytes(b) + bytes([c & 0xFF, c >> 8])

class Fleet:
    def __init__(self, args):
        self.args, self.writers, self.up = args, set(), asyncio.Event()
        self.registered, self.cycles, self.requests = set(), {}, 0
        self.memory, self.writes = {}, 0
        self.lateness, self.reconnect_started, self.reconnected_at = [], None, None
        self.bad = set(random.Random(7).sample(range(args.devices), int(args.devices * args.bad)))
    def cycle(self, index, now):
        last = self.cycles.get(index)
        if last is not None: self.lateness.append((now - last) * 1000 - self.args.poll * 1000)
        self.cycles[index] = now

async def dtu(index, fleet):
    args = fleet.args
    reg = (args.prefix + str(index).zfill(args.reglen - len(args.prefix))).encode()
    backoff = 1
    await asyncio.sleep(random.random() * args.ramp)
    while True:
        await fleet.up.wait()
        try: reader, writer = await asyncio.open_connection(args.host, args.port)
        except OSError:
            await asyncio.sleep(backoff * random.uniform(.8, 1.2)); backoff = min(backoff * 2, 30); continue
        fleet.writers.add(writer)
        try:
            writer.write(reg); await writer.drain()
            if await asyncio.wait_for(reader.readexactly(6), 10) != ACK: raise ConnectionError
            backoff = 1; fleet.registered.add(index)   # a successful registration resets the backoff
            if fleet.reconnect_started and len(fleet.registered) == args.devices and not fleet.reconnected_at:
                fleet.reconnected_at = time.monotonic()
            buffer = b''
            while True:
                chunk = await reader.read(512)
                if not chunk: break
                buffer += chunk
                while len(buffer) >= 8:
                    frame, buffer = buffer[:8], buffer[8:]
                    unit, fc, address, quantity = frame[0], frame[1], *struct.unpack('>HH', frame[2:6])
                    if index in fleet.bad: continue   # a dead meter behind a live DTU
                    now = time.monotonic(); fleet.requests += 1
                    if address == 0: fleet.cycle(index, now)
                    if args.rtt: await asyncio.sleep(args.rtt / 1000 * random.uniform(.5, 1.5))
                    if fc == 6:   # a write is remembered per meter and echoed
                        fleet.memory[(index, unit, address)] = quantity; fleet.writes += 1; writer.write(frame); continue
                    data = b''.join(struct.pack('>H', fleet.memory.get((index, unit, address + i), (index + address + i) & 0xFFFF)) for i in range(quantity))
                    writer.write(rtu(bytes([unit, fc, len(data)]) + data))
        except (OSError, asyncio.IncompleteReadError, asyncio.TimeoutError, ConnectionError): pass
        finally:
            fleet.writers.discard(writer); fleet.registered.discard(index); fleet.cycles.pop(index, None)
            writer.close()
        await asyncio.sleep(backoff * random.uniform(.8, 1.2))

def percentile(values, p):
    if not values: return None
    values = sorted(values); return round(values[min(len(values) - 1, int(len(values) * p))], 1)

async def main():
    p = argparse.ArgumentParser()
    p.add_argument('--host', default='127.0.0.1'); p.add_argument('--port', type=int, default=18502)
    p.add_argument('--devices', type=int, default=1000); p.add_argument('--prefix', default='S'); p.add_argument('--reglen', type=int, default=8)
    p.add_argument('--poll', type=float, default=10); p.add_argument('--rtt', type=float, default=0); p.add_argument('--bad', type=float, default=0)
    p.add_argument('--duration', type=float, default=300); p.add_argument('--ramp', type=float, default=10)
    p.add_argument('--outage-at', type=float, default=0); p.add_argument('--outage', type=float, default=30)
    args = p.parse_args(); fleet = Fleet(args); fleet.up.set()
    tasks = [asyncio.create_task(dtu(i, fleet)) for i in range(args.devices)]
    started = time.monotonic(); report = []; first_full = None; steady = []
    while time.monotonic() - started < args.duration:
        await asyncio.sleep(5)
        elapsed = time.monotonic() - started
        if first_full is None and len(fleet.registered) == args.devices: first_full = round(elapsed, 1)
        if args.outage_at and fleet.reconnect_started is None and elapsed >= args.outage_at:   # every connection drops at once
            fleet.up.clear(); steady, fleet.lateness = steady + fleet.lateness, []
            for w in list(fleet.writers): w.close()
            await asyncio.sleep(args.outage); fleet.reconnect_started = time.monotonic(); fleet.up.set()
        report.append(dict(t=round(elapsed), registered=len(fleet.registered), requests=fleet.requests, writes=fleet.writes))
        print(json.dumps(report[-1]), file=sys.stderr, flush=True)
    for t in tasks: t.cancel()
    late = steady + fleet.lateness
    summary = dict(devices=args.devices, bad=len(fleet.bad), poll=args.poll, rtt=args.rtt, allRegisteredAfterS=first_full,
                   requestsPerSecond=round(fleet.requests / (time.monotonic() - started), 1), writes=fleet.writes,
                   latenessMs=dict(samples=len(late), p50=percentile(late, .5), p99=percentile(late, .99), max=percentile(late, 1)))
    if fleet.reconnect_started: summary['reconnectAllS'] = round(fleet.reconnected_at - fleet.reconnect_started, 1) if fleet.reconnected_at else None
    print(json.dumps(summary))

if __name__ == '__main__': asyncio.run(main())
