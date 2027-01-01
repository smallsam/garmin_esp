#!/usr/bin/env python3
"""Serial console over Wi-Fi. Turn on Settings > Debugging over Wi-Fi first.
  netlog.py HOST                 print the log kept so far
  netlog.py HOST -f              ... and follow it
  netlog.py HOST COMMAND...      run a console command and print what is logged in the next 3 seconds"""
import sys, time, urllib.error, urllib.request

def read(host, pos):
    with urllib.request.urlopen(f'http://{host}/api/log?since={pos}', timeout=5) as r:
        text = r.read().decode('utf-8', 'replace')
    last = text.rfind('\n#next=')                       # the last line says where to go on
    return text[:last], int(text[last + 7:])

def main():
    if len(sys.argv) < 2: sys.exit(__doc__)
    host, args = sys.argv[1], sys.argv[2:]
    follow = args == ['-f']
    try: text, pos = read(host, 0)
    except urllib.error.HTTPError as e: sys.exit(f'{e}: {e.read().decode()}')
    if args and not follow:
        req = urllib.request.Request(f'http://{host}/api/command', ' '.join(args).encode(), {'X-Garmin-ESP': '1'})
        print(urllib.request.urlopen(req, timeout=5).read().decode(), file=sys.stderr)
    else: print(text, end='', flush=True)
    end = time.time() + 3
    while follow or (args and time.time() < end):
        time.sleep(0.5)
        try: text, pos = read(host, pos)
        except OSError: continue                        # restarting, or out of reach for a moment
        print(text, end='', flush=True)

try: main()
except KeyboardInterrupt: pass
