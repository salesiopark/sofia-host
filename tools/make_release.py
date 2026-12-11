"""Make a host's release: the zip of its plugin package with the built runtime, and its entry in catalog.json.

    python tools/make_release.py <host id> [--out DIR]        (default DIR: dist/)

  1. builds the runtime with hosts/<id>/release.json's "build" command (run by this Python in the host's folder;
     {build} is a fresh folder), so the zip never takes a stale build from the working tree;
  2. copies the host's git-tracked files except release.json's "exclude" (a name ending in / is a folder,
     * is a wildcard) into <id>/, the built files into <id>/build/, and this repository's LICENSE;
  3. writes DIR/<id>-<version>-<platform>.zip (top folder <id>/: the folder name a plugin install wants),
     DIR/SHA256SUMS.txt, and the package's entry in catalog.json at the top of this repository.

The version is sofia-plugin.json's. The zip's URL in the catalog is the GitHub release of the tag <id>-v<version>
(make that tag and release with the zip). "sofia-script" is the language version the runtime was built and
tested with (the sofia-script folder next to this repository). Every file is written as a temp file first.
"""
import fnmatch
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
GITHUB = 'https://github.com/salesiopark/sofia-host'
CATALOG = os.path.join(REPO, 'catalog.json')


def git(*args, cwd=REPO):
    return subprocess.run(['git', '-c', 'core.quotepath=false'] + list(args), cwd=cwd, check=True,
                          capture_output=True, text=True, encoding='utf-8').stdout


def excluded(rel, patterns):
    for p in patterns:
        if p.endswith('/'):
            if rel.startswith(p):
                return True
        elif fnmatch.fnmatchcase(rel, p):       # (* also matches /)
            return True
    return False


def sofia_script_version():
    """The VERSION of the sofia-script next to this repository, and whether its language files are those of its tag."""
    core = os.environ.get('SOFIA_SCRIPT_DIR') or os.path.join(os.path.dirname(REPO), 'sofia-script')
    version = None
    with open(os.path.join(core, 'sofia.py'), encoding='utf-8') as f:
        for line in f:
            if line.startswith('VERSION = '):
                version = line.split('=', 1)[1].strip().strip("'\"")
    changed = git('diff', '--name-only', 'v' + version, '--', '0-AST-interpreter', '1-bytecode', '2-c', cwd=core).split()
    if changed:
        sys.exit(f'make_release: sofia-script differs from its tag v{version} in {len(changed)} files; release it first')
    return version


def write_atomic(path, data):
    tmp = path + '.part'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)


def main(argv):
    if not argv or argv[0].startswith('-'):
        print(__doc__, file=sys.stderr)
        return 2
    hid = argv[0]
    out = os.path.abspath(argv[argv.index('--out') + 1]) if '--out' in argv else os.path.join(REPO, 'dist')
    host = os.path.join(REPO, 'hosts', hid)
    with open(os.path.join(host, 'sofia-plugin.json'), encoding='utf-8') as f:
        manifest = json.load(f)
    with open(os.path.join(host, 'release.json'), encoding='utf-8') as f:
        rel = json.load(f)
    if manifest['id'] != hid:
        sys.exit(f'make_release: sofia-plugin.json says id {manifest["id"]!r}, the folder is {hid!r}')
    dirty = git('status', '--porcelain', '--', f'hosts/{hid}').strip()
    if dirty and '--allow-dirty' not in argv:
        sys.exit(f'make_release: hosts/{hid} has changes that are not committed:\n{dirty}')
    version, platform = manifest['version'], rel['platform']
    language = rel.get('requires') or sofia_script_version()

    tracked = [p[len(f'hosts/{hid}/'):] for p in git('ls-files', '-z', '--', f'hosts/{hid}').split('\0') if p]
    files = sorted(p for p in tracked if not excluded(p, rel['exclude']))

    with tempfile.TemporaryDirectory(prefix=f'sofia-host-{hid}-') as tmp:
        build = os.path.join(tmp, 'build')
        os.makedirs(build)
        cmd = [sys.executable] + [a.replace('{build}', build) for a in rel['build']]
        if subprocess.run(cmd, cwd=host).returncode != 0:
            sys.exit('make_release: the build failed')
        built = sorted(os.listdir(build))

        os.makedirs(out, exist_ok=True)
        name = f'{hid}-{version}-{platform}.zip'
        zpath = os.path.join(out, name)
        with zipfile.ZipFile(zpath + '.part', 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
            for p in files:
                data = open(os.path.join(host, p), 'rb').read()
                if p.endswith('.cmd'):              # cmd.exe wants CRLF
                    data = data.replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')
                z.writestr(f'{hid}/{p}', data)
            for b in built:
                z.write(os.path.join(build, b), f'{hid}/build/{b}')
            z.write(os.path.join(REPO, 'LICENSE'), f'{hid}/LICENSE')
            names = z.namelist()
        bad = [n for n in names if '__pycache__' in n or n.endswith('.pyc') or '/test/' in n or '..' in n.split('/')]
        if bad or len(names) != len(set(names)):
            os.remove(zpath + '.part')
            sys.exit(f'make_release: unexpected entries {bad[:5]}')
        os.replace(zpath + '.part', zpath)

    data = open(zpath, 'rb').read()
    digest = hashlib.sha256(data).hexdigest()
    write_atomic(os.path.join(out, 'SHA256SUMS.txt'), f'{digest}  {name}\n'.encode('utf-8'))

    entry = {
        'id': hid, 'name': manifest.get('name', hid), 'version': version,
        'description': manifest.get('description', ''), 'platform': platform,
        'requires': {'sofia-script': language},
        'url': f'{GITHUB}/releases/download/{hid}-v{version}/{name}',
        'sha256': digest, 'size': len(data),
    }
    catalog = {'format': 1, 'packages': []}
    if os.path.isfile(CATALOG):
        with open(CATALOG, encoding='utf-8') as f:
            catalog = json.load(f)
    catalog['packages'] = sorted([p for p in catalog['packages'] if not (p['id'] == hid and p.get('platform') == platform)]
                                 + [entry], key=lambda p: (p['id'], p.get('platform', '')))
    write_atomic(CATALOG, (json.dumps(catalog, ensure_ascii=False, indent=2) + '\n').encode('utf-8'))

    print(zpath)
    print(f'{len(names)} files, {len(data) / 1e6:.1f} MB, sha256 {digest}')
    print(f'built: {", ".join(built)}; sofia-script {language}')
    print(f'catalog.json: {hid} {version} {platform}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
