"""Package the DLL import closure and a small explicit GStreamer plugin set.

No compiler, SDK headers, static libraries, debug symbols or unused plugins ship.
Run from the repository root. Python's standard library is the only dependency.
"""
import argparse
import json
import pathlib
import shutil
import struct

p=argparse.ArgumentParser()
p.add_argument('--sdk', default='.tools/gstreamer')
p.add_argument('--exe', default='build/lantern.exe')
p.add_argument('--toolchain', default='.tools/llvm-mingw-20260616-ucrt-x86_64/bin')
p.add_argument('--output', default='out/Lantern')
a=p.parse_args()
sdk=pathlib.Path(a.sdk).resolve()
dest=pathlib.Path(a.output).resolve()
dest.mkdir(parents=True, exist_ok=True)
if any(dest.iterdir()):
    raise SystemExit('Use an empty output directory to avoid stale dependencies')

def imports(file):
    data=file.read_bytes()
    pe=struct.unpack_from('<I',data,0x3c)[0]
    n=struct.unpack_from('<H',data,pe+6)[0]
    optional=pe+24
    optional_size=struct.unpack_from('<H',data,pe+20)[0]
    magic=struct.unpack_from('<H',data,optional)[0]
    directories=optional+(112 if magic==0x20b else 96)
    sections=[]
    for i in range(n):
        virtual_size,rva,size,offset=struct.unpack_from('<IIII',data,optional+optional_size+i*40+8)
        sections.append((rva,max(virtual_size,size),offset))
    def pos(rva):
        for start,size,offset in sections:
            if start<=rva<start+size:
                return offset+rva-start
        raise ValueError(f'Invalid PE RVA in {file}')
    def name(rva):
        offset=pos(rva)
        return data[offset:data.index(b'\0',offset)].decode('ascii')
    found=[]
    rva,size=struct.unpack_from('<II',data,directories+8)
    if rva:
        offset=pos(rva)
        while any(data[offset:offset+20]):
            found.append(name(struct.unpack_from('<I',data,offset+12)[0]))
            offset+=20
    delay_rva,_=struct.unpack_from('<II',data,directories+13*8)
    if delay_rva:
        offset=pos(delay_rva)
        image_base=struct.unpack_from('<Q' if magic==0x20b else '<I',data,optional+(24 if magic==0x20b else 28))[0]
        while any(data[offset:offset+32]):
            attributes,name_address=struct.unpack_from('<II',data,offset)
            found.append(name(name_address if attributes&1 else name_address-image_base))
            offset+=32
    return found

search={f.name.lower():f for directory in [sdk/'bin',pathlib.Path(a.toolchain)] if directory.exists() for f in directory.glob('*.dll')}
pending=[]
def copy(source,target):
    target.parent.mkdir(parents=True,exist_ok=True)
    shutil.copy2(source,target)
    pending.append(target)

copy(pathlib.Path(a.exe),dest/'lantern.exe')
launcher=pathlib.Path(a.exe).with_name('lantern-ui.exe')
if launcher.exists():
    copy(launcher,dest/'lantern-ui.exe')
plugins=['coreelements','app','typefindfunctions','webrtc','nice','dtls','srtp','sctp','rtp','rtpmanager',
         'nvcodec','amfcodec','qsv','d3d11','wasapi2','audioconvert','audioresample','opus','videoparsersbad',
         'audiotestsrc']
for plugin in plugins:
    choices=list((sdk/'lib/gstreamer-1.0').glob(f'*gst{plugin}.dll'))
    if choices:
        copy(choices[0],dest/'lib/gstreamer-1.0'/choices[0].name)
    elif plugin not in ['amfcodec','qsv']:
        raise SystemExit(f'Required plugin missing: {plugin}')
scanner=sdk/'libexec/gstreamer-1.0/gst-plugin-scanner.exe'
if scanner.exists():
    copy(scanner,dest/'libexec/gstreamer-1.0'/scanner.name)
copied=set()
external=set()
while pending:
    for dep in imports(pending.pop()):
        key=dep.lower()
        if key in copied:
            continue
        if key in search:
            copied.add(key)
            copy(search[key],dest/search[key].name)
        else:
            external.add(dep)
# GStreamer locates plugins relative to its DLL; isolate the selected plugin set
# from any other GStreamer installations with the launcher.
(dest/'Launch.cmd').write_text('@echo off\nset "PATH=%~dp0;%PATH%"\nset "GST_PLUGIN_SYSTEM_PATH_1_0=%~dp0lib\\gstreamer-1.0"\nset "GST_PLUGIN_SCANNER=%~dp0libexec\\gstreamer-1.0\\gst-plugin-scanner.exe"\n"%~dp0lantern.exe" %*\n',encoding='utf-8')
for file in ['LICENSE','THIRD_PARTY.md','README.md']:
    shutil.copy2(file,dest/file)
shutil.copytree('docs',dest/'docs')
licenses=sdk/'share/licenses'
if licenses.exists():
    shutil.copytree(licenses,dest/'licenses')
manifest=dict(dlls=sorted(copied),system_or_driver_imports=sorted(external),
              bytes=sum(f.stat().st_size for f in dest.rglob('*') if f.is_file()))
(dest/'manifest.json').write_text(json.dumps(manifest,indent=2),encoding='utf-8')
print(json.dumps(manifest,indent=2))
