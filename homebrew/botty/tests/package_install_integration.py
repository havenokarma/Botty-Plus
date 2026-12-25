"""Real service + ShadowMount queue fixture: install complete PKG releases in order."""
import json, pathlib, socket, subprocess, tempfile, time, urllib.request, urllib.error
from rtorrent_fixture import RtorrentFixture
from shadow_fixture import ShadowFixture
ROOT=pathlib.Path(__file__).resolve().parents[1]

def free_port():
    with socket.socket() as sock: sock.bind(('127.0.0.1',0)); return sock.getsockname()[1]

def run_scenario(fail):
 with tempfile.TemporaryDirectory(prefix='botty-packages-') as tmp:
  root=pathlib.Path(tmp);complete=root/'downloads/complete';complete.mkdir(parents=True)
  release=complete/'Game Release';dlc=release/'DLC';dlc.mkdir(parents=True)
  members=[('Game.pkg',4000,'base','01.000.000'),('Patch.pkg',2000,'patch','01.001.000'),('DLC/DLC.pkg',1000,'dlc','01.000.000')]
  packages=[];files=[]
  for relative,size,kind,version in members:
   path=release/relative;path.write_bytes(b'x'*size)
   files.append(dict(name='Game Release/'+relative,length=size,bytesCompleted=size))
   packages.append(dict(name=path.name,path=str(path),directory=False,installable=True,title_id='PPSA12345',
                        title_name='Fixture Game',content_id='EP0000-PPSA12345_00-FIXTURE0000000',version=version,
                        sdk_version=0,kind=kind,replaceable=False,installed=False,base_installed=False,base_queued=False,
                        has_icon=False,icon_revision='',size_bytes=size))
  other=release/'Other.pkg';other.write_bytes(b'y'*100)
  packages.append(dict(name='Other.pkg',path=str(other),directory=False,installable=True,title_id='PPSA99999',
                       title_name='Other',version='01.000.000',kind='base',installed=False,base_installed=False,
                       base_queued=False,size_bytes=100))
  total=sum(size for _,size,_,_ in members)
  entries=[dict(id=1,hashString='a'*40,name='Game Release',status=6,percentDone=1,leftUntilDone=0,totalSize=total,
                sizeWhenDone=total,downloadDir=str(complete),rateDownload=0,rateUpload=0,error=0,errorString='',files=files)]
  rpc=RtorrentFixture(entries);shadow=ShadowFixture({},packages=packages);shadow.delay=.12;shadow.package_fail=fail
  port=free_port();token=''
  def request(path,body=None,expected=200):
   req=urllib.request.Request(f'http://127.0.0.1:{port}'+path,data=None if body is None else json.dumps(body).encode(),
                              headers={'X-Botty-Token':token,'Content-Type':'application/json'})
   try: result=urllib.request.urlopen(req,timeout=10)
   except urllib.error.HTTPError as error: result=error
   data=json.loads(result.read());assert result.status==expected,(path,result.status,data);return data
  process=subprocess.Popen([str(ROOT/'build/botty-native'),'--root',str(root),'--ui',str(ROOT/'ui'),
                            '--port',str(port),'--rpc-port',str(rpc.server_port),'--shadow-port',str(shadow.port)],
                           stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
  try:
   for _ in range(100):
    try: token=request('/api/bootstrap')['token'];break
    except (OSError,urllib.error.URLError): time.sleep(.05)
   else: raise AssertionError('Service startup timed out')
   state=request('/api/state');torrent=state['torrents'][0]
   assert state['packageInstallSupported'] and not state['packageInstallBusy'] and torrent['packageContent'] and not torrent['packageInstalled'],state
   request('/api/install-packages',{'id':1},202)
   adds=[data['path'] for route,data in shadow.calls if route.endswith('/packages/queue') and data.get('action')=='add']
   assert adds==[str(release/'Game.pkg'),str(release/'Patch.pkg'),str(release/'DLC/DLC.pkg')],adds
   assert sum(route.endswith('/packages/queue') and data.get('action')=='start' for route,data in shadow.calls)==1
   seen_running=False
   for _ in range(300):
    tasks=request('/api/processing')['tasks']
    install=next((task for task in tasks if task.get('kind')=='package'),None)
    if install and install['status']=='running':
     assert install['total']==total and 0<=install['bytes']<=total,install
     seen_running=True
    state=request('/api/state')
    if (state['torrents'][0]['packageInstalled'] or fail) and not state['packageInstallBusy']: break
    time.sleep(.01)
   assert seen_running
   if fail:
    assert not state['torrents'][0]['packageInstalled'] and not state['packageInstallBusy'],state
    error=request('/api/install-packages',{'id':1},400)['error']
    assert 'fixture package installation failed' in error or 'busy' in error.lower(),error
   else:
    assert state['torrents'][0]['packageInstalled'] and not state['packageInstallBusy'],state
    assert not any(task.get('kind')=='package' for task in request('/api/processing')['tasks'])
    error=request('/api/install-packages',{'id':1},400)['error']
    assert 'already' in error.lower() or 'install' in error.lower(),error
    # Deleting the torrent removes exact members and empty parents, but leaves
    # an unrelated file and its parent untouched.
    request('/api/torrent',{'action':'remove-data','id':1,'confirmed':True})
    assert not (release/'Game.pkg').exists() and not (release/'Patch.pkg').exists()
    assert not (release/'DLC').exists() and (release/'Other.pkg').read_bytes()==b'y'*100
    assert request('/api/state')['torrents']==[]
  finally:
   process.terminate();process.wait(timeout=5);shadow.close();rpc.shutdown()

def run_nested_cleanup():
 with tempfile.TemporaryDirectory(prefix='botty-cleanup-') as tmp:
  root=pathlib.Path(tmp);complete=root/'downloads/complete';complete.mkdir(parents=True)
  for name in ['Nested/A/B/file.bin','Nested/A/C/file.bin','Solo/X/file.bin','Nested/A/keep.txt']:
   path=complete/name;path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(b'data')
  files=[dict(name=name,length=4,bytesCompleted=4) for name in ['Nested/A/B/file.bin','Nested/A/C/file.bin','Solo/X/file.bin']]
  entries=[dict(id=1,hashString='b'*40,name='Nested release',status=6,percentDone=1,leftUntilDone=0,totalSize=12,
                sizeWhenDone=12,downloadDir=str(complete),rateDownload=0,rateUpload=0,error=0,errorString='',files=files)]
  rpc=RtorrentFixture(entries);shadow=ShadowFixture({});port=free_port();token=''
  def request(path,body=None,expected=200):
   req=urllib.request.Request(f'http://127.0.0.1:{port}'+path,data=None if body is None else json.dumps(body).encode(),
                              headers={'X-Botty-Token':token,'Content-Type':'application/json'})
   try: result=urllib.request.urlopen(req,timeout=10)
   except urllib.error.HTTPError as error: result=error
   data=json.loads(result.read());assert result.status==expected,(path,result.status,data);return data
  process=subprocess.Popen([str(ROOT/'build/botty-native'),'--root',str(root),'--ui',str(ROOT/'ui'),
                            '--port',str(port),'--rpc-port',str(rpc.server_port),'--shadow-port',str(shadow.port)],
                           stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
  try:
   for _ in range(100):
    try: token=request('/api/bootstrap')['token'];break
    except (OSError,urllib.error.URLError): time.sleep(.05)
   else: raise AssertionError('Service startup timed out')
   assert request('/api/torrent',{'action':'remove-data','id':1,'confirmed':True})=={}
   assert not (complete/'Solo').exists()
   assert not (complete/'Nested/A/B').exists() and not (complete/'Nested/A/C').exists()
   assert (complete/'Nested/A/keep.txt').exists() and (complete/'Nested/A').is_dir()
   assert complete.exists() and request('/api/state')['torrents']==[]
  finally:
   process.terminate();process.wait(timeout=5);shadow.close();rpc.shutdown()

run_scenario(False)
run_scenario(True)
run_nested_cleanup()
print('PKG installation and deletion cleanup: queue order, progress, completion, failure, repeated install, empty parents and preserved unrelated files passed')
