/**
 * Packages the app into a standalone Windows folder with its own .exe.
 *
 * Everything the app runs is already bundled into dist/ by esbuild, so the
 * sources, dev tooling and node_modules are all left out.
 */
import { execFileSync } from 'node:child_process';
import path from 'node:path';
import { existsSync, readFileSync, rmSync } from 'node:fs';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const out = path.join(root, 'release');
const wpdHelper = path.join(root, 'build', 'iphone-wpd-probe.exe');

/** Paths kept out of the package, matched against app-relative paths. */
const IGNORE = [
  /^\/src($|\/)/,
  /^\/scripts($|\/)/,
  /^\/release($|\/)/,
  /^\/build($|\/)/,
  /^\/node_modules($|\/)/,
  /^\/dist\/(tools|uitest|probe)($|\/)/,
  /^\/\.git($|\/)/,
  /^\/tsconfig\.json$/,
  /^\/package-lock\.json$/,
  /^\/README\.md$/,
];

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

// A pull can change the packager while node_modules still contains the old ZIP extractor.
const manifest = JSON.parse(readFileSync(path.join(root, 'package.json'), 'utf8'));
const installedPackager = path.join(root, 'node_modules', '@electron', 'packager', 'package.json');
const requiredVersion = manifest.devDependencies['@electron/packager'];
if (!existsSync(installedPackager) ||
    JSON.parse(readFileSync(installedPackager, 'utf8')).version !== requiredVersion) {
  const npm = process.env.npm_execpath;
  if (!npm) throw new Error('Run npm run package to update the packaging dependencies.');
  console.log('Updating Electron Packager to ' + requiredVersion + '…');
  execFileSync(process.execPath, [npm, 'install', '--ignore-scripts', '--no-audit', '--no-fund'], {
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

const paths = await packager({
  dir: root,
  out,
  name: 'iOS Transfer',
  platform: 'win32',
  arch: 'x64',
  icon: path.join(root, 'build', 'icon.ico'),
  asar: true,
  extraResource: [wpdHelper],
  overwrite: true,
  prune: true,
  ignore: IGNORE,
  appVersion: '1.0.0',
  win32metadata: {
    CompanyName: 'iOS Transfer',
    FileDescription: 'Copy iPhone photos and videos to Windows over USB 3',
    ProductName: 'iOS Transfer',
    InternalName: 'iOS Transfer',
  },
});

for (const created of paths) {
  console.log('packaged -> ' + path.join(created, 'iOS Transfer.exe'));
}

process.on('uncaughtException', bail);
process.on('unhandledRejection', bail);
