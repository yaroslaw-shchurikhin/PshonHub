from configparser import ConfigParser
from hashlib import sha256
from pathlib import Path, PurePosixPath
import argparse
import json
import os
import re
import subprocess
import sys
import tarfile
import time

TOOL_FILES = frozenset(('.meson-subproject-wrap-hash.txt', '.wraplock'))
FAILED_MARKER = '.pshon_sdk_verify_failed'
UNVERIFIED_MARKER = '.pshon_sdk_unverified'
STAMP_NAME = 'pshon_sdk_verified.stamp'
ARTIFACT_SUFFIXES = frozenset(('.o', '.obj', '.a', '.lib'))
REVISION = re.compile(r'[0-9a-f]{40}')
DIGEST = re.compile(r'[0-9a-f]{64}')
CANDIDATE = re.compile(r'pshon-[a-z0-9_-]+-([0-9a-f]{40})')


class failure_t(Exception):
    pass


class rebuild_t(Exception):
    pass


def fail(message):
    raise failure_t(message)


def git(path, *args):
    result = subprocess.run(['git', '-C', str(path), *args], capture_output=True, text=True)
    if result.returncode:
        fail(f'git {" ".join(args)} failed in {path}: {result.stderr.strip()}')
    return result.stdout


def reject_links(root):
    for current, directories, files in os.walk(root, followlinks=False):
        directories[:] = [name for name in directories if name != '.git']
        for name in directories + files:
            if (Path(current) / name).is_symlink():
                fail(f'Unexpected SDK link {Path(current) / name}')


def check_checkout(checkout, revision):
    if checkout.is_symlink():
        fail(f'Unexpected SDK link {checkout}')
    if not checkout.is_dir():
        fail(f'Missing SDK checkout {checkout}')
    entry = checkout / '.git'
    if entry.is_symlink() or not entry.exists():
        fail(f'Missing SDK checkout metadata {checkout}')
    head = git(checkout, 'rev-parse', 'HEAD').strip()
    if revision is not None and head != revision:
        fail(f'SDK revision differs from pin {checkout}')
    for line in git(checkout, 'status', '--porcelain', '--untracked-files=all', '--ignored').splitlines():
        if line[3:] not in TOOL_FILES:
            fail(f'Modified SDK checkout {checkout}: {line}')
    reject_links(checkout)
    return head


def check_git_wrap(root, wrap, entry):
    revision = entry.get('revision', '')
    if not REVISION.fullmatch(revision):
        fail(f'SDK pin is not a full commit {wrap}')
    checkout = root / entry.get('directory', wrap.stem)
    if checkout.is_symlink():
        fail(f'Unexpected SDK link {checkout}')
    if checkout.exists():
        check_checkout(checkout, revision)
    return (wrap.name, 'git', revision), entry.get('directory', wrap.stem)


def read_archive(archive, directory):
    files = {}
    directories = {directory}
    with tarfile.open(archive, 'r:*') as tar:
        pax = dict(tar.pax_headers)
        for member in tar:
            path = PurePosixPath(member.name)
            if path.is_absolute() or '..' in path.parts or not path.parts or path.parts[0] != directory:
                fail(f'Unsafe SDK archive entry {member.name}')
            if member.isdir():
                directories.add(path.as_posix())
            elif member.isfile():
                files[path.as_posix()] = tar.extractfile(member).read()
                directories.update(parent.as_posix() for parent in path.parents if parent.parts)
            else:
                fail(f'Unexpected SDK archive entry {member.name}')
    return pax, files, directories


def check_source(root, source, files, directories):
    for name, data in files.items():
        path = root / name
        if path.is_symlink() or not path.is_file() or path.read_bytes() != data:
            fail(f'SDK source differs from pin {path}')
    for current, subdirectories, names in os.walk(source, followlinks=False):
        relative = Path(current).relative_to(root)
        for name in subdirectories:
            path = Path(current) / name
            if path.is_symlink():
                fail(f'Unexpected SDK link {path}')
            if (relative / name).as_posix() not in directories:
                fail(f'Unexpected SDK file {path}')
        for name in names:
            path = Path(current) / name
            if path.is_symlink():
                fail(f'Unexpected SDK link {path}')
            if (relative / name).as_posix() not in files and not (Path(current) == source and name in TOOL_FILES):
                fail(f'Unexpected SDK file {path}')


def check_file_wrap(root, wrap, entry):
    for key in ('directory', 'source_filename', 'source_hash'):
        if not entry.get(key):
            fail(f'Incomplete SDK wrap {wrap}')
    if not DIGEST.fullmatch(entry['source_hash']):
        fail(f'Invalid SDK archive hash {wrap}')
    directory = entry['directory']
    if '/' in directory or '\\' in directory or directory in ('.', '..'):
        fail(f'Invalid SDK directory {wrap}')
    packages = root / 'packagefiles'
    archive = packages / entry['source_filename']
    if packages.is_symlink() or archive.is_symlink() or not archive.is_file():
        fail(f'Invalid SDK archive {archive}')
    if sha256(archive.read_bytes()).hexdigest() != entry['source_hash']:
        fail(f'Invalid SDK archive {archive}')
    pax, files, directories = read_archive(archive, directory)
    candidate = CANDIDATE.fullmatch(directory)
    if candidate and pax.get('comment') != candidate.group(1):
        fail(f'Archive revision mismatch {archive}')
    source = root / directory
    if source.is_symlink():
        fail(f'Unexpected SDK link {source}')
    if source.exists():
        if not source.is_dir():
            fail(f'Unexpected SDK file {source}')
        check_source(root, source, files, directories)
    return (wrap.name, 'file', directory + ':' + entry['source_hash']), directory


def check_wrap(root, wrap):
    if wrap.is_symlink():
        fail(f'Unexpected SDK link {wrap}')
    config = ConfigParser(interpolation=None)
    config.read(wrap, encoding='utf-8')
    if 'wrap-git' in config:
        return check_git_wrap(root, wrap, config['wrap-git'])
    if 'wrap-file' in config:
        return check_file_wrap(root, wrap, config['wrap-file'])
    fail(f'Unsupported SDK wrap {wrap}')


def submodule_paths(base, subdir):
    modules = base / '.gitmodules'
    if modules.is_symlink() or not modules.is_file():
        return []
    config = ConfigParser(interpolation=None, strict=False)
    config.read_string(re.sub(r'^\s+', '', modules.read_text(encoding='utf-8'), flags=re.MULTILINE))
    paths = []
    for section in config.sections():
        path = PurePosixPath(config[section].get('path', ''))
        if len(path.parts) == 2 and path.parts[0] == subdir and path.parts[1].startswith('pshon-'):
            paths.append(path)
    return sorted(paths)


def check_submodule(base, path):
    checkout = base / path
    head = check_checkout(checkout, None)
    if (base / '.git').exists():
        if git(base, 'rev-parse', f'HEAD:{path.as_posix()}').strip() != head:
            fail(f'SDK revision differs from pin {checkout}')
    return (path.as_posix(), 'submodule', head), path.parts[1]


def verify(base, subdir):
    root = base / subdir
    if root.is_symlink() or not root.is_dir():
        fail(f'Missing SDK directory {root}')
    wraps = sorted(root.glob('pshon-*.wrap'))
    records = []
    pinned_dirs = set()
    for wrap in wraps:
        record, pinned = check_wrap(root, wrap)
        records.append(record)
        pinned_dirs.add(pinned)
    wrapped = {wrap.stem for wrap in wraps}
    for path in submodule_paths(base, subdir):
        if path.parts[1] not in wrapped:
            record, pinned = check_submodule(base, path)
            records.append(record)
            pinned_dirs.add(pinned)
    if not records:
        fail(f'No pinned SDK dependencies in {root}')
    manifest = ''.join('\0'.join(record) + '\n' for record in records)
    return sha256(manifest.encode('utf-8')).hexdigest() + '\n', pinned_dirs


def check_configured_sdk(base, build_dir, subdir, pinned_dirs):
    info_file = build_dir / 'meson-info' / 'intro-buildsystem_files.json'
    if not info_file.is_file():
        return
    entries = json.loads(info_file.read_text(encoding='utf-8'))
    raw_sdk_dir = base / subdir
    resolved_sdk_dir = raw_sdk_dir.resolve()
    for entry in entries:
        raw_path = Path(entry)
        candidates = []
        try:
            candidates.append(raw_path.relative_to(raw_sdk_dir))
        except ValueError:
            pass
        try:
            candidates.append(raw_path.resolve().relative_to(resolved_sdk_dir))
        except (OSError, ValueError):
            pass
        for rel in candidates:
            if not rel.parts:
                continue
            part = rel.parts[0]
            if not part.startswith('pshon-'):
                continue
            if (raw_sdk_dir / part).is_symlink():
                fail(f'Unexpected SDK link {raw_sdk_dir / part}')
            if part not in pinned_dirs:
                fail(f'{build_dir} is configured against unpinned or stale SDK directory {part}. Reconfigure the build')


def newest_source_mtime(root):
    newest = 0.0
    for current, directories, names in os.walk(root, followlinks=False):
        directories[:] = [name for name in directories if name != '.git']
        for name in names:
            path = Path(current) / name
            if not path.is_symlink():
                newest = max(newest, path.stat().st_mtime)
    return newest


def purge_artifacts(base, build_dir, subdir, since):
    removed = 0
    for module in (build_dir / subdir).glob('pshon-*'):
        source_dir = base / subdir / module.name
        latest_src = newest_source_mtime(source_dir) if source_dir.is_dir() else 0.0
        for current, directories, names in os.walk(module, followlinks=False):
            for name in names:
                path = Path(current) / name
                if path.suffix in ARTIFACT_SUFFIXES and not path.is_symlink():
                    mtime = path.stat().st_mtime
                    if mtime >= since and mtime > latest_src:
                        path.unlink()
                        removed += 1
    return removed


def write_if_changed(path, text):
    if path.is_file() and path.read_text(encoding='utf-8') == text:
        return
    path.write_text(text, encoding='utf-8')


def record_failure(stamp, started):
    marker = stamp.parent / FAILED_MARKER
    if not marker.exists():
        marker.write_text(f'{started!r}\n', encoding='utf-8')
    stamp.unlink(missing_ok=True)


def publish_stamp(base, subdir, stamp, digest, pinned_dirs):
    build_dir = stamp.parent
    if (build_dir / UNVERIFIED_MARKER).exists():
        fail('Build directory was configured with verify_sdk=false. Create a fresh build directory')
    check_configured_sdk(base, build_dir, subdir, pinned_dirs)
    marker = build_dir / FAILED_MARKER
    if marker.exists():
        try:
            since = float(marker.read_text(encoding='utf-8').split()[0])
        except (OSError, ValueError, IndexError):
            since = 0.0
        removed = purge_artifacts(base, build_dir, subdir, since)
        marker.unlink()
        if removed:
            stamp.unlink(missing_ok=True)
            raise rebuild_t(f'Removed {removed} SDK build artifacts produced while verification failed. Run the build again')
    write_if_changed(stamp, digest)


def check_build(base, subdir, build_dir, digest, pinned_dirs):
    if (build_dir / UNVERIFIED_MARKER).exists():
        fail(f'{build_dir} was configured with verify_sdk=false')
    if (build_dir / FAILED_MARKER).exists():
        fail(f'{build_dir} was used while SDK verification failed. Rebuild it')
    check_configured_sdk(base, build_dir, subdir, pinned_dirs)
    options = build_dir / 'meson-info' / 'intro-buildoptions.json'
    if options.is_file():
        for option in json.loads(options.read_text(encoding='utf-8')):
            if option.get('name') == 'verify_sdk' and not option.get('subproject') and option.get('value') is not True:
                fail(f'{build_dir} has verify_sdk disabled')
    stamp = build_dir / STAMP_NAME
    if not stamp.is_file() or stamp.read_text(encoding='utf-8') != digest:
        fail(f'{build_dir} was not built against the verified SDK')


def main(argv):
    started = time.time()
    parser = argparse.ArgumentParser()
    parser.add_argument('subdir')
    parser.add_argument('--stamp')
    parser.add_argument('--check-build')
    parser.add_argument('--mark-unverified')
    args = parser.parse_args(argv)
    base = Path(__file__).resolve().parent
    if args.mark_unverified:
        directory = Path(args.mark_unverified)
        directory.mkdir(parents=True, exist_ok=True)
        (directory / UNVERIFIED_MARKER).touch()
        return 0
    stamp = Path(args.stamp).resolve() if args.stamp else None
    try:
        digest, pinned_dirs = verify(base, args.subdir)
        if args.check_build:
            check_build(base, args.subdir, Path(args.check_build).resolve(), digest, pinned_dirs)
        if stamp:
            publish_stamp(base, args.subdir, stamp, digest, pinned_dirs)
    except failure_t as error:
        if stamp:
            record_failure(stamp, started)
        print(error, file=sys.stderr)
        return 1
    except rebuild_t as notice:
        print(notice, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
