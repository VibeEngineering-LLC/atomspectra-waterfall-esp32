"""Inline each screen's module, then store gzip bytes directly in flash."""
from pathlib import Path
import gzip
import sys

web = Path(__file__).parent
dest = Path(sys.argv[1])
dest.mkdir(exist_ok=True, parents=True)
for name, script in [('monitor', 'quality'), ('waterfall', 'events')]:
    html = (web / (name+'.html')).read_bytes()
    js = (web / (script+'.js')).read_bytes()
    assert b'</script' not in js.lower()
    marker = b'<script>'
    position = html.index(marker, html.index(b'/common-time.js'))
    data = html[:position] + marker + js + b'\n</script>\n' + html[position:]
    output = dest / (name+'.html.gz')
    compressed = gzip.compress(data, compresslevel=9, mtime=0)
    if not output.exists() or output.read_bytes() != compressed:
        output.write_bytes(compressed)
