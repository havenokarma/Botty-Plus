#!/usr/bin/env python3
"""RuTracker release description proxy for Botty+ (topic body -> plain text)."""
import hashlib, hmac, html, os, pathlib, re, time, urllib.request
from html.parser import HTMLParser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

KEY = pathlib.Path(os.environ.get('BOTTY_TOPIC_KEY_FILE', '/opt/botty-artwork/api-key')).read_text().strip()
PROXY = os.environ.get('BOTTY_TOPIC_PROXY', 'http://127.0.0.1:30240').rstrip('/')
CACHE = pathlib.Path(os.environ.get('BOTTY_TOPIC_CACHE', '/var/cache/botty-topic'))
TTL = int(os.environ.get('BOTTY_TOPIC_TTL', '86400'))
MAX = 24000
UA = 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36'

class PostBodyParser(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.in_body = False
        self.depth = 0
        self.skip = 0
        self.parts = []
        self.done = False
    def handle_starttag(self, tag, attrs):
        if self.done:
            return
        attrs = dict(attrs)
        if not self.in_body:
            if tag == 'div' and 'post_body' in (attrs.get('class') or '').split():
                self.in_body = True
                self.depth = 1
            return
        if tag == 'div':
            self.depth += 1
        if tag in ('script', 'style'):
            self.skip += 1
        if tag == 'br':
            self.parts.append('\n')
        elif tag in ('p', 'div', 'li', 'tr', 'h1', 'h2', 'h3', 'h4', 'blockquote'):
            self.parts.append('\n')
        elif tag in ('td', 'th'):
            self.parts.append(' ')
    def handle_startendtag(self, tag, attrs):
        if self.in_body and tag == 'br':
            self.parts.append('\n')
    def handle_endtag(self, tag):
        if not self.in_body or self.done:
            return
        if tag in ('script', 'style'):
            if self.skip:
                self.skip -= 1
            return
        if tag == 'div':
            self.depth -= 1
            if self.depth == 0:
                self.in_body = False
                self.done = True
                return
            self.parts.append('\n')
        elif tag in ('p', 'li', 'tr', 'blockquote'):
            self.parts.append('\n')
    def handle_data(self, data):
        if self.in_body and not self.done and not self.skip:
            self.parts.append(data)

def parse(html_text):
    parser = PostBodyParser()
    parser.feed(html_text)
    text = ''.join(parser.parts).replace('\xa0', ' ')
    lines = []
    blank = False
    for raw in text.splitlines():
        line = ' '.join(raw.split())
        if line:
            lines.append(line)
            blank = False
        elif lines and not blank:
            lines.append('')
            blank = True
    out = '\n'.join(lines).strip()
    if len(out) > MAX:
        cut = out.rfind('\n', 0, MAX)
        out = out[:cut if cut > 0 else MAX].rstrip()
    return out

def fetch_topic(tid):
    cache = CACHE / (tid + '.txt')
    try:
        if cache.is_file() and time.time() - cache.stat().st_mtime < TTL:
            data = cache.read_text(encoding='utf-8')
            if data:
                return data, 'HIT'
    except OSError:
        pass
    url = PROXY + '/forum/viewtopic.php?t=' + tid
    req = urllib.request.Request(url, headers={'User-Agent': UA})
    with urllib.request.urlopen(req, timeout=75) as response:
        raw = response.read(4 * 1024 * 1024)
    try:
        document = raw.decode('cp1251')
    except UnicodeDecodeError:
        document = raw.decode('utf-8', 'replace')
    if 'post_body' not in document:
        raise RuntimeError('RuTracker topic body unavailable')
    text = parse(document)
    if not text:
        raise RuntimeError('RuTracker topic has no description')
    try:
        CACHE.mkdir(parents=True, exist_ok=True)
        tmp = cache.with_suffix('.tmp.' + str(os.getpid()))
        tmp.write_text(text, encoding='utf-8')
        tmp.replace(cache)
    except OSError:
        pass
    return text, 'MISS'

class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        print('%s %s' % (self.log_date_time_string(), fmt % args), flush=True)
    def do_GET(self):
        if not hmac.compare_digest(self.headers.get('X-Api-Key', ''), KEY):
            self.send_error(403)
            return
        from urllib.parse import urlsplit, parse_qs
        query = parse_qs(urlsplit(self.path).query)
        tid = (query.get('t') or [''])[0]
        if not re.fullmatch(r'[0-9]{1,10}', tid):
            self.send_error(400)
            return
        try:
            text, status = fetch_topic(tid)
        except Exception as error:
            print('topic %s failed: %s' % (tid, error), flush=True)
            body = b'Release description temporarily unavailable'
            self.send_response(502)
            self.send_header('Content-Type', 'text/plain; charset=utf-8')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        body = text.encode('utf-8')
        self.send_response(200)
        self.send_header('Content-Type', 'text/plain; charset=utf-8')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('X-Cache', status)
        self.end_headers()
        self.wfile.write(body)

if __name__ == '__main__':
    CACHE.mkdir(parents=True, exist_ok=True)
    print('botty-topic listening on 127.0.0.1:9698', flush=True)
    ThreadingHTTPServer(('127.0.0.1', 9698), Handler).serve_forever()
