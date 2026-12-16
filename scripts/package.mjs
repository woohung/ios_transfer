/**
 * Packages the app into a standalone Windows folder with its own .exe.
 *
 * Everything the app runs is already bundled into dist/ by esbuild, so the
 * sources, dev tooling and node_modules are all left out.
 */
import { execFileSync } from 'node:child_process';
import path from 'node:path';
import { copyFileSync, cpSync, existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync } from 'node:fs';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const out = path.join(root, 'release');
const packageCache = path.join(root, '.package-cache');
const packageTemp = path.join(packageCache, 'tmp');
const wpdHelper = path.join(root, 'build', 'iphone-wpd-probe.exe');

/** The output folder cannot be replaced while the packaged app is running. */
function bail(err) {
  const code = err && err.code;
  if (code === 'EBUSY' || code === 'EPERM' || code === 'ENOTEMPTY') {
    console.error(
      '\nCannot replace release/ — the packaged app is still running.\n' +
        'Close "iOS Transfer", then run this again.\n' +
        '(npm start runs the latest code without packaging.)\n',
    );
    process.exit(1);
  }
  throw err;
}

if (!existsSync(wpdHelper)) throw new Error('The Windows WPD helper is missing from build/.');
mkdirSync(packageTemp, { recursive: true });

// A pull can change the packager while node_modules still contains the old ZIP extractor.
const manifest = JSON.parse(readFileSync(path.join(root, 'package.json'), 'utf8'));
const installedPackager = path.join(root, 'node_modules', '@electron', 'packager', 'package.json');
const requiredVersion = manifest.devDependencies['@electron/packager'];
if (!existsSync(installedPackager) ||
    JSON.parse(readFileSync(installedPackager, 'utf8')).version !== requiredVersion) {
  const npm = process.env.npm_execpath;
  if (!npm) throw new Error('Run npm run package to update the packaging dependencies.');
  console.log('Updating Electron Packager to ' + requiredVersion + '…');
  execFileSync(process.execPath, [
    npm, 'install', '--ignore-scripts', '--no-audit', '--no-fund',
    '--cache', path.join(packageCache, 'npm'),
  ], {
    cwd: root,
    stdio: 'inherit',
  });
}
const { packager } = await import('@electron/packager');

try {
  rmSync(out, { recursive: true, force: true });
} catch (err) {
  bail(err);
}

const electronVersion = JSON.parse(
  readFileSync(path.join(root, 'node_modules', 'electron', 'package.json'), 'utf8'),
).version;
const work = mkdtempSync(path.join(packageTemp, 'build-'));
const source = path.join(work, 'app');
let paths;
try {
  mkdirSync(path.join(source, 'dist'), { recursive: true });
  copyFileSync(path.join(root, 'package.json'), path.join(source, 'package.json'));
  for (const directory of ['main', 'preload', 'renderer']) {
    cpSync(path.join(root, 'dist', directory), path.join(source, 'dist', directory), { recursive: true });
  }
  paths = await packager({
    dir: source,
    electronVersion,
    out,
    tmpdir: work,
    download: {
      cacheRoot: path.join(packageCache, 'electron'),
      tempDirectory: work,
    },
    name: 'iOS Transfer',
    platform: 'win32',
    arch: 'x64',
    icon: path.join(root, 'build', 'icon.ico'),
    asar: true,
    extraResource: [wpdHelper],
    overwrite: true,
    prune: false,
    appVersion: '1.0.0',
    win32metadata: {
      CompanyName: 'iOS Transfer',
      FileDescription: 'Copy iPhone photos and videos to Windows over USB 3',
      ProductName: 'iOS Transfer',
      InternalName: 'iOS Transfer',
    },
  });
} finally {
  rmSync(work, { recursive: true, force: true });
}

for (const created of paths) {
  console.log('packaged -> ' + path.join(created, 'iOS Transfer.exe'));
}

process.on('uncaughtException', bail);
process.on('unhandledRejection', bail);
