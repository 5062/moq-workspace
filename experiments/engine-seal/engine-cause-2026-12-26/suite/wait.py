def _relay():
    for p in os.listdir('/proc'):
        try:
            if p.isdigit() and open(f'/proc/{p}/comm').read().startswith('moq-relay'): return True
        except OSError: pass
_n=time.monotonic()
while not _relay():
    time.sleep(0.2)
    if time.monotonic()-_n>90: raise SystemExit('no relay')
time.sleep(24)
