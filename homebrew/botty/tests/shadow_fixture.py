"""Scoped ShadowMount worker double: only temporary paths supplied by the test."""
import json, pathlib, shutil, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

class ShadowFixture:
    def __init__(self, paths=None, online=True, packages=None):
        self.paths = paths if paths is not None else {}
        self.online = online
        self.packages = packages if packages is not None else []
        self.queue = []
        self.queue_running = False
        self.queue_completed = 0
        self.queue_total = 0
        self.package_fail = False
        self.task = None
        self.calls = []
        self.delay = .4
        self.fail = False
        self.fail_reason = ""
        self.lose_status = False
        owner = self
        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *args): pass
            def do_POST(self):
                data = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
                owner.calls.append((self.path, data))
                code, out = owner.handle(self.path, data)
                self.send_response(code); self.send_header('Content-Type', 'application/json'); self.end_headers()
                self.wfile.write(json.dumps(out).encode())
        self.server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.port = self.server.server_port
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
    def close(self): self.server.shutdown(); self.server.server_close()
    def queue_state(self):
        return dict(status=0, queue_running=self.queue_running, queue_completed=self.queue_completed,
                    queue_total=self.queue_total, entries=[dict(item) for item in self.queue])
    def start_package_queue(self):
        queue = [dict(item) for item in self.queue]
        total = len(queue)
        job_id = (self.task or {}).get('job_id', 0) + 1
        self.queue_running = True
        self.queue_completed = 0
        self.queue_total = total
        first = queue[0]
        self.task = dict(job_id=job_id, active=True, state='preparing', queue_running=True, queue_count=total,
                         queue_completed=0, queue_total=total, package_kind=first['kind'], title_id=first.get('title_id', ''),
                         title_name=first.get('title_name', ''), processed_bytes=0, total_bytes=first.get('size_bytes', 0),
                         speed_bytes_per_second=1, elapsed_ms=1, result_status=0, result_error='')
        task = self.task
        def finish():
            time.sleep(self.delay / 2)
            completed_bytes = 0
            for index, package in enumerate(queue):
                size = package.get('size_bytes', 0)
                task.update(state='installing', active=True, queue_running=True, queue_count=total - index,
                            queue_completed=index, queue_total=total, package_kind=package['kind'],
                            title_id=package.get('title_id', ''), title_name=package.get('title_name', ''),
                            processed_bytes=size // 2, total_bytes=size, speed_bytes_per_second=1)
                time.sleep(self.delay / 2)
                completed_bytes += size
                task.update(queue_completed=index + 1, processed_bytes=size)
            if self.package_fail:
                self.queue_running = False
                task.update(state='failed', active=False, queue_running=False, queue_count=0,
                            result_status=5, result_error='fixture package installation failed')
                return
            self.queue.clear()
            self.queue_running = False
            self.queue_completed = total
            self.queue_total = total
            task.update(state='completed', active=False, queue_running=False, queue_count=0, queue_completed=total,
                        queue_total=total, processed_bytes=completed_bytes, total_bytes=completed_bytes,
                        result_status=0, result_error='')
        threading.Thread(target=finish, daemon=True).start()
    def handle(self, route, data):
        out = dict(status=0)
        if route.endswith('/version'):
            out['capabilities'] = ['botty_background_storage_v1'] if self.online else []
        elif route.endswith('/packages/queue'):
            action = data.get('action', 'status')
            if action == 'status':
                return 200, self.queue_state()
            if action == 'add':
                if self.queue_running or any(task and task.get('active') for task in [self.task]):
                    return 409, dict(status=16, error='storage_busy')
                package = next((dict(item) for item in self.packages if item['path'] == data.get('path')), None)
                if package is None or not package.get('installable', True):
                    return 400, dict(status=22, error='pkg_invalid')
                if any(item['path'] == package['path'] for item in self.queue):
                    return 409, dict(status=17, error='pkg_queued')
                if package.get('kind') == 'base' and package.get('installed'):
                    return 409, dict(status=17, error='pkg_already_installed')
                if package.get('kind') != 'base' and not package.get('base_installed', False) and not any(item.get('kind') == 'base' for item in self.queue):
                    return 409, dict(status=2, error='pkg_base_missing')
                self.queue.append(package)
                return 200, self.queue_state()
            if action == 'clear':
                keep = 1 if self.queue_running else 0
                self.queue_total -= max(0, len(self.queue) - keep)
                self.queue = self.queue[:keep]
                return 200, self.queue_state()
            if action == 'start':
                if not self.queue or (self.task and self.task.get('active')):
                    return 409, dict(status=16, error='storage_busy')
                self.start_package_queue()
                return 202, dict(status=0, **self.task)
            return 400, dict(status=22, error='invalid action')
        elif route.endswith('/packages'):
            directory = pathlib.Path(data.get('path', ''))
            entries = [dict(item) for item in self.packages if pathlib.Path(item['path']).parent == directory]
            out.update(path=str(directory), parent=str(directory.parent), offset=0, limit=256, truncated=False,
                       roots=['/data'], entries=entries)
        elif route.endswith('/games'):
            out['games'] = [dict(title_id=k,path=v) for k,v in self.paths.items()]
        elif route.endswith('/games/info'):
            path = str(self.paths[data['title_id']]);out.update(title_id=data['title_id'], source_available=pathlib.Path(path).exists(), path=path, image_backed=path.endswith('.ffpfsc'), source_type='image' if path.endswith('.ffpfsc') else 'folder')
        elif route.endswith('/manual/add'):
            path = pathlib.Path(data['path']);self.paths['PPSA12348' if path.name=='demo.exfat' else path.name[:9]] = str(path)
        elif route.endswith('/games/storage/status'):
            if self.lose_status: return 503, dict(status=5, error='fixture connection lost')
            if self.task is None: out.update(job_id=0, state='idle', active=False, queue_running=False, queue_count=0)
            else:
                if 'job_id' in data: assert data['job_id'] == self.task['job_id']
                out.update(self.task)
        elif route.endswith('/games/move') or route.endswith('/games/delete'):
            title = data['title_id'];source = pathlib.Path(self.paths[title])
            assert source.is_absolute() and str(source).startswith('/'), source
            if data['expected_source'] != str(source): return 409, dict(status=116, error='Source changed')
            operation = route.rsplit('/',1)[1]
            dest = pathlib.Path(data['destination_dir'])/source.name if operation == 'move' else None
            self.task = dict(active=True, queue_running=False, queue_count=0, job_id=(self.task or {}).get('job_id',0)+1, title_id=title, source=str(source), destination=str(dest) if dest else '', operation=operation, state='transferring' if dest else 'deleting', processed_bytes=1, total_bytes=2, processed_files=1, total_files=2, speed_bytes_per_second=1, elapsed_ms=1, result_error='')
            task = self.task
            def finish():
                time.sleep(self.delay)
                if self.fail:
                    task.update(state='failed', active=False, result_error='Busy fixture', result_error_reason=self.fail_reason)
                    if self.fail_reason: task.update(processed_bytes=0, processed_files=0)
                    return
                if dest: shutil.move(str(source),str(dest));self.paths[title]=str(dest)
                elif source.is_dir(): shutil.rmtree(source)
                else: source.unlink()
                task.update(state='completed',active=False,processed_bytes=2,processed_files=2)
            threading.Thread(target=finish, daemon=True).start()
            return 202, dict(status=0, **task)
        return 200, out
