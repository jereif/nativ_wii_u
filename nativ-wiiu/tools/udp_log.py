"""Receives the Wii U's live log (runtime/platform/wiiu/udplog_wiiu.c; NATIV_LOG_UDP=<this PC's address> in
override.txt) into build/log_udp_<date>.txt, each line with this PC's time. Says when the console goes quiet or the
GPU stops finishing work. Ctrl+C ends it.

  python udp_log.py [--port 4405] [--seconds N]
"""
import argparse, datetime, os, re, socket, time

ap = argparse.ArgumentParser()
ap.add_argument('--port', type=int, default=4405)
ap.add_argument('--seconds', type=float, default=0, help='stop after N seconds (0: until Ctrl+C)')
a = ap.parse_args()
out = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'build',
                   'log_udp_%s.txt' % datetime.datetime.now().strftime('%m%d_%H%M%S'))
os.makedirs(os.path.dirname(out), exist_ok=True)
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
s.bind(('0.0.0.0', a.port))
s.settimeout(0.5)
f = open(out, 'w', encoding='utf-8', buffering=1)
print('listening on UDP port %d -> %s' % (a.port, os.path.normpath(out)), flush=True)

def note(text):
    line = '%s %s' % (datetime.datetime.now().strftime('%H:%M:%S.%f')[:-3], text)
    f.write(line + '\n')
    return line

start = last = time.monotonic()
quiet = False
retired, since, hung = None, 0, False
try:
    while not a.seconds or time.monotonic() - start < a.seconds:
        try:
            data = s.recv(2048)
        except socket.timeout:
            if not quiet and retired is not None and time.monotonic() - last > 3:
                quiet = True
                print(note('=== SILENCE: nothing from the console for 3 s ==='), flush=True)
            continue
        last, quiet = time.monotonic(), False
        text = data.decode('utf-8', 'replace').rstrip('\n')
        line = note(text)
        m = re.match(r'beat \d+ .* gpu (\d+)/(\d+) sd (\d+)', text)
        if not m:
            if not text.startswith('th '):
                print(line, flush=True)
            continue
        r, sub, sd = map(int, m.groups())
        if r != retired or r >= sub:
            retired, since, hung = r, time.monotonic(), False
        elif not hung and time.monotonic() - since > 3:
            hung = True
            print(note('=== GPU: no work finished for 3 s while the CPU is alive ==='), flush=True)
        fs = re.search(r" fs \d+ '(\w+|-)' (\d+) ms", text)
        if fs and int(fs.group(2)) > 3000:
            print(note('=== FILES: %s has not returned for %s ms ===' % fs.groups()), flush=True)
        if sd > 3000:
            print(note('=== SD: a write to the card has been stuck for %d ms ===' % sd), flush=True)
except KeyboardInterrupt:
    pass
print('saved', os.path.normpath(out))
