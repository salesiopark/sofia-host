"""Make a host's release: the zip of its plugin package with the built runtime, and its entry in catalog.json.

    python tools/make_release.py <package dir> [--out DIR]        (default DIR: dist/<id>-v<version>/)

Examples:
    python tools/make_release.py ../sofia-host-pixel
    python tools/make_release.py ../sofia-host-arduino/hosts/rp2040

  1. checks that the package folder has no uncommitted git changes and verifies sofia-script tag compatibility;
  2. builds the runtime with <package>/release.json's "build" command (run by this Python in the package folder;
     {build} is a fresh folder), so the zip never takes a stale build from the working tree;
  3. copies the package's git-tracked files except release.json's "exclude" (a name ending in / is a folder,
     * is a wildcard) into <id>/, the built files into <id>/build/, and LICENSE;
  4. writes DIR/<id>-<version>-<platform>.zip (top folder <id>/: the folder name a plugin install wants),
     DIR/SHA256SUMS.txt, and the package's entry in catalog.json at the top of this registry repository.
"""
import fnmatch
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REGISTRY = os.path.dirname(HERE)
CATALOG = os.path.join(REGISTRY, 'catalog.json')
ALLOW_RE = re.compile(r'^https://github\.com/salesiopark/sofia-host(?:-[a-z0-9]+)*/releases/download/')


def git(*args, cwd=REGISTRY):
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


def parse_ver(v):
    return tuple(int(x) if x.isdigit() else 0 for x in str(v).split('-', 1)[0].split('+', 1)[0].split('.'))


def sofia_script_version(declared_requires=None):
    """Verify sofia-script next to the workspace against its git tag and return the required language version."""
    core = os.environ.get('SOFIA_SCRIPT_DIR') or os.path.join(os.path.dirname(REGISTRY), 'sofia-script')
    version = None
    with open(os.path.join(core, 'sofia.py'), encoding='utf-8') as f:
        for line in f:
            if line.startswith('VERSION = '):
                version = line.split('=', 1)[1].strip().strip("'\"")
    if not version:
        sys.exit('make_release: could not read VERSION from sofia-script/sofia.py')

    if declared_requires:
        if parse_ver(declared_requires) > parse_ver(version):
            sys.exit(f'make_release: release.json requires sofia-script {declared_requires}, '
                     f'which is newer than local sofia-script {version}')
        # Even when a host declares a minimum bytecode-compatible version (e.g. pre-built MCU firmware),
        # verify the AST interpreter & bytecode compiler match that tag.
        changed = git('diff', '--name-only', 'v' + declared_requires, '--',
                      '0-AST-interpreter', '1-bytecode', cwd=core).split()
        if changed:
            sys.exit(f'make_release: sofia-script AST/bytecode differs from tag v{declared_requires} '
                     f'in {len(changed)} files; release sofia-script first')
        return declared_requires

    changed = git('diff', '--name-only', 'v' + version, '--',
                  '0-AST-interpreter', '1-bytecode', '2-c', cwd=core).split()
    if changed:
        sys.exit(f'make_release: sofia-script differs from its tag v{version} in {len(changed)} files; release it first')
    return version


def write_atomic(path, data):
    tmp = path + '.part'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)


def resolve_package_dir(arg):
    cand = os.path.abspath(arg)
    if os.path.isfile(os.path.join(cand, 'sofia-plugin.json')):
        return cand
    legacy = os.path.join(REGISTRY, 'hosts', arg)
    if os.path.isfile(os.path.join(legacy, 'sofia-plugin.json')):
        return legacy
    sys.exit(f'make_release: no sofia-plugin.json in {cand}')


def find_license(host_dir, repo_root):
    for d in (host_dir, repo_root, REGISTRY):
        p = os.path.join(d, 'LICENSE')
        if os.path.isfile(p):
            return p
    sys.exit(f'make_release: LICENSE not found in {host_dir} or {repo_root}')


def main(argv):
    if not argv or argv[0].startswith('-'):
        print(__doc__, file=sys.stderr)
        return 2
    host = resolve_package_dir(argv[0])
    repo_root = os.path.normpath(git('rev-parse', '--show-toplevel', cwd=host).strip())

    with open(os.path.join(host, 'sofia-plugin.json'), encoding='utf-8') as f:
        manifest = json.load(f)
    with open(os.path.join(host, 'release.json'), encoding='utf-8') as f:
        rel = json.load(f)

    hid = manifest['id']
    if os.path.basename(host) != hid and os.path.basename(host) != f'sofia-host-{hid}':
        sys.exit(f'make_release: sofia-plugin.json says id {hid!r}, unexpected folder {os.path.basename(host)!r}')

    repo_slug = rel.get('repo')
    if not repo_slug or not isinstance(repo_slug, str):
        sys.exit('make_release: release.json must specify "repo" (e.g. "salesiopark/sofia-host-pixel")')

    dirty = git('status', '--porcelain', '--', '.', cwd=host).strip()
    if dirty and '--allow-dirty' not in argv:
        sys.exit(f'make_release: {host} has changes that are not committed:\n{dirty}')

    version, platform = manifest['version'], rel['platform']
    language = sofia_script_version(rel.get('requires'))
    out = (os.path.abspath(argv[argv.index('--out') + 1]) if '--out' in argv
           else os.path.join(REGISTRY, 'dist', f'{hid}-v{version}'))

    name = f'{hid}-{version}-{platform}.zip'
    url = f'https://github.com/{repo_slug}/releases/download/{hid}-v{version}/{name}'
    if not ALLOW_RE.match(url):
        sys.exit(f'make_release: release URL {url} does not match sofia-ide ALLOW rule')

    tracked = [p for p in git('ls-files', '-z', '--', '.', cwd=host).split('\0') if p]
    files = sorted(p for p in tracked if not excluded(p, rel['exclude']))
    license_path = find_license(host, repo_root)

    with tempfile.TemporaryDirectory(prefix=f'sofia-host-{hid}-') as tmp:
        build = os.path.join(tmp, 'build')
        os.makedirs(build)
        cmd = [sys.executable] + [a.replace('{build}', build) for a in rel['build']]
        if subprocess.run(cmd, cwd=host).returncode != 0:
            sys.exit('make_release: the build failed')
        built = sorted(os.listdir(build))

        os.makedirs(out, exist_ok=True)
        zpath = os.path.join(out, name)
        with zipfile.ZipFile(zpath + '.part', 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
            for p in files:
                data = open(os.path.join(host, p), 'rb').read()
                if p.endswith('.cmd'):              # cmd.exe wants CRLF
                    data = data.replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')
                z.writestr(f'{hid}/{p}', data)
            for b in built:
                z.write(os.path.join(build, b), f'{hid}/build/{b}')
            z.write(license_path, f'{hid}/LICENSE')
            names = z.namelist()
        bad = [n for n in names if '__pycache__' in n or n.endswith('.pyc') or '/test/' in n or '..' in n.split('/')]
        if bad or len(names) != len(set(names)):
            os.remove(zpath + '.part')
            sys.exit(f'make_release: unexpected or duplicate entries {bad[:5]}')
        os.replace(zpath + '.part', zpath)

    data = open(zpath, 'rb').read()
    digest = hashlib.sha256(data).hexdigest()
    write_atomic(os.path.join(out, 'SHA256SUMS.txt'), f'{digest}  {name}\n'.encode('utf-8'))

    entry = {
        'id': hid, 'name': manifest.get('name', hid), 'version': version,
        'description': manifest.get('description', ''), 'platform': platform,
        'requires': {'sofia-script': language},
        'url': url,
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
    print(f'catalog.json: {hid} {version} {platform} -> {url}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
