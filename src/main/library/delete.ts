import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { existsSync } from 'node:fs';
import path from 'node:path';
import { app } from 'electron';
import { createInterface } from 'node:readline';
import type { Asset } from '../../shared/types';

interface DeleteResult {
  id: string;
  error: string | null;
}

export async function deleteFromPhotos(
  udid: string,
  assets: Array<Pick<Asset, 'id' | 'name' | 'size'>>,
  hashOriginal: (id: string, signal: AbortSignal) => Promise<string>,
): Promise<DeleteResult[]> {
  if (process.platform !== 'win32') {
    throw new Error('Deleting from this app requires Windows. You can delete items in Photos on the iPhone.');
  }

  const helper = app.isPackaged
    ? path.join(process.resourcesPath, 'iphone-wpd-probe.exe')
    : path.join(app.getAppPath(), 'dist', 'probe', 'iphone-wpd-probe.exe');
  if (!existsSync(helper)) {
    throw new Error('Windows deletion helper is missing. Install the Windows build that includes it.');
  }

  const child = spawn(helper, ['delete', udid.replace(/-/g, '')], { windowsHide: true });
  child.stderr.resume();
  // A stopped helper can close its input before Node finishes writing.
  child.stdin.on('error', () => {});
  const abort = new AbortController();
  const closed = once(child, 'close').finally(() => abort.abort());
  const lines = createInterface({ input: child.stdout, crlfDelay: Infinity });
  const reported = new Map<string, DeleteResult>();
  const hashErrors = new Map<string, string>();
  let message = 'Windows did not confirm deletion. Check Photos on the iPhone.';
  let timeout: NodeJS.Timeout;
  function waitFor(stage: string, milliseconds = 30_000): void {
    clearTimeout(timeout);
    timeout = setTimeout(() => {
      message = 'Timed out while ' + stage + '. Check Photos on the unlocked iPhone before retrying.';
      child.kill();
    }, milliseconds);
  }

  waitFor('starting the Windows deletion helper');
  await Promise.all([
    closed,
    (async () => {
      const request = assets.map(({ name, size }) => Buffer.from(name, 'utf8').toString('hex') + '\t' + size);
      child.stdin.write(request.join('\r\n') + '\r\n\r\n');
      for await (const line of lines) {
        if (!line.trim()) continue;
        const result = JSON.parse(line) as { id?: string; hashId?: string; stage?: string; error: string | null };
        if (result.stage) {
          waitFor(result.stage, result.stage.startsWith('reading ') ? 120_000 : 30_000);
        } else if (result.hashId) {
          const asset = assets[Number(result.hashId)];
          if (!asset) throw new Error('The Windows helper returned an unknown item.');
          waitFor('reading ' + asset.id + ' through AFC', 120_000);
          let hash = '';
          try {
            hash = await Promise.race([
              hashOriginal(asset.id, abort.signal),
              closed.then(() => { throw new Error('The Windows helper stopped.'); }),
            ]);
          } catch (err) {
            hashErrors.set(asset.id, (err as Error).message);
          }
          if (abort.signal.aborted) break;
          waitFor('waiting for Windows to verify ' + asset.id);
          child.stdin.write(hash + '\r\n');
        } else if (result.id) {
          const asset = assets[Number(result.id)];
          if (!asset) throw new Error('The Windows helper returned an unknown item.');
          waitFor('waiting for the next Windows result');
          reported.set(asset.id, { id: asset.id, error: hashErrors.get(asset.id) ?? result.error });
        } else if (result.error) {
          message = result.error;
        }
      }
    })(),
  ]).finally(() => {
    clearTimeout(timeout);
    lines.close();
    if (child.exitCode === null) child.kill();
  });

  return assets.map(({ id }) => reported.get(id) ?? { id, error: message });
}
