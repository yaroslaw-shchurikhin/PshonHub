from configparser import ConfigParser
from hashlib import sha256
from pathlib import Path
import subprocess
import sys
import tarfile

root = Path(__file__).resolve().parent / sys.argv[1]
for wrap in root.glob('pshon-*.wrap'):
    config = ConfigParser()
    config.read(wrap)
    if 'wrap-git' in config:
        checkout = root / wrap.stem
        if checkout.is_symlink():
            sys.exit(f'Unexpected SDK link {checkout}')
        if checkout.exists():
            if not (checkout / '.git').exists():
                sys.exit(f'Missing SDK checkout metadata {checkout}')
            def git(*args):
                return subprocess.check_output(['git', '-C', checkout, *args], text=True).strip()
            if git('rev-parse', 'HEAD') != config['wrap-git']['revision']:
                sys.exit(f'SDK revision differs from pin {checkout}')
            if git('diff', '--name-only', 'HEAD') or git('ls-files', '--others', '--exclude-standard', 'src', 'include'):
                sys.exit(f'Modified SDK checkout {checkout}')
        continue
    entry = config['wrap-file']
    archive = root / 'packagefiles' / entry['source_filename']
    if sha256(archive.read_bytes()).hexdigest() != entry['source_hash']:
        sys.exit(f'Invalid SDK archive {archive}')
    source = root / entry['directory']
    if source.is_symlink():
        sys.exit(f'Unexpected SDK link {source}')
    if not source.exists():
        continue
    with tarfile.open(archive) as tar:
        expected = set()
        for member in tar:
            if member.isfile():
                path = root / member.name
                expected.add(path)
                if not path.is_file() or path.read_bytes() != tar.extractfile(member).read():
                    sys.exit(f'SDK source differs from pin {path}')
    for path in source.rglob('*'):
        if path.is_symlink() or (path.is_file() and path not in expected and path.name not in ('.meson-subproject-wrap-hash.txt', '.wraplock')):
            sys.exit(f'Unexpected SDK file {path}')
