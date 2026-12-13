"""Fetch only pinned Vosk model/runtime dependencies. Run before Gradle."""
from pathlib import Path
import hashlib
import urllib.request
import shutil

root = Path(__file__).resolve().parent
cache = root / '.tools'
cache.mkdir(exist_ok=True)

def fetch(name, url, sha, target):
    src = cache / name
    if not src.exists() or hashlib.sha256(src.read_bytes()).hexdigest() != sha:
        with urllib.request.urlopen(url, timeout=90) as response:
            data = response.read()
        if hashlib.sha256(data).hexdigest() != sha:
            raise ValueError('Checksum mismatch for ' + name)
        src.write_bytes(data)
    dst = root / 'app' / target
    dst.parent.mkdir(exist_ok=True, parents=True)
    shutil.copyfile(src, dst)
    print('OK ', dst.name)

fetch('cn.zip','https://alphacephei.com/vosk/models/vosk-model-small-cn-0.22.zip',
      '3af8b0e7e0f835ae9d414ce5df580237a3cfb08d586c9fbbb0f7ff29ad5b14ba','src/main/assets/cn.zip')
fetch('vosk.aar','https://repo.maven.apache.org/maven2/com/alphacephei/vosk-android/0.3.75/vosk-android-0.3.75.aar',
      'ab2f8b91ac8051561aa325546b35fed9a68b36b8121bac5c6fb927525c4adfad','libs/vosk.aar')
fetch('jna.aar','https://repo.maven.apache.org/maven2/net/java/dev/jna/jna/5.18.1/jna-5.18.1.aar',
      '7f053e3ec99e14dd71259c82c1c8a02738d64a13c31226b2acc170f3060951e0','libs/jna.aar')
fetch('apache.txt','https://www.apache.org/licenses/LICENSE-2.0.txt',
      'cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30','src/main/assets/LICENSE-2.0.txt')
