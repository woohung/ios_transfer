import { spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { once } from 'node:events';
import { existsSync } from 'node:fs';
import path from 'node:path';
import { app } from 'electron';
import { createInterface } from 'node:readline';
import type { Asset } from '../../shared/types';
import type { AfcPool } from '../device/session';

interface DeleteResult {
  id: string;
  error: string | null;
}

let worker: ReturnType<typeof openWorker> | undefined;
let closing: Promise<void> | undefined;

export async function closeDeleteSession(reason = 'The iPhone session closed.'): Promise<void> {
  const current = worker;
  worker = undefined;
  if (current && !current.abort.signal.aborted) {
    current.disconnect(reason);
    closing = current.closed.then(() => undefined, () => undefined);
  }
  await closing;
}

function openWorker(udid: string) {
  if (process.platform !== 'win32') {
    throw new Error('Deleting from this app requires Windows. You can delete items in Photos on the iPhone.');
  }

  const helper = app.isPackaged
    ? path.join(process.resourcesPath, 'iphone-wpd-probe.exe')
    : path.join(app.getAppPath(), 'build', 'iphone-wpd-probe.exe');
  if (!existsSync(helper)) {
    throw new Error('Windows deletion helper is missing. Install the Windows build that includes it.');
  }

  const child = spawn(helper, ['delete', udid.replace(/-/g, '')], { windowsHide: true });
  child.stderr.resume();
  child.stdin.on('error', () => {});
  const abort = new AbortController();
  const closed = once(child, 'close').then(([code, signal]) => ({ code: code as number | null, signal: signal as string | null }))
    .finally(() => abort.abort());
  void closed.catch(() => undefined);
  const lines = createInterface({ input: child.stdout, crlfDelay: Infinity });
  const iterator = lines[Symbol.asyncIterator]();
  return {
    udid, child, abort, closed, iterator,
    disconnect(reason: string) {
      abort.abort(reason);
      // EOF cancels a pending hash or the next batch. Give an already-issued
      // WPD call a short window to report its actual result.
      child.stdin.end();
      const cleanup = setTimeout(() => child.kill(), 3000);
      cleanup.unref();
      void closed.then(
        () => clearTimeout(cleanup),
        () => clearTimeout(cleanup),
      );
    },
  };
}

export async function deleteFromPhotos(
  udid: string,
  assets: Array<Pick<Asset, 'id' | 'name' | 'size'>>,
  hashOriginal: (id: string, signal: AbortSignal, onRead: (bytes: number) => void) => Promise<string>,
  onStatus: (message: string) => void,
): Promise<DeleteResult[]> {
  if (worker?.udid !== udid || worker.abort.signal.aborted || worker.child.killed) {
    await closeDeleteSession();
    worker = openWorker(udid);
  }
  const { child, abort, closed, iterator } = worker;
  const reported = new Map<string, DeleteResult>();
  const hashErrors = new Map<string, string>();
  let message: string | undefined;
  let timeout: NodeJS.Timeout | undefined;
  let lastStatus = '';
  const showStatus = (status: string) => {
    if (status !== lastStatus) onStatus(status);
    lastStatus = status;
  };
  const reportReading = (stage: string, read?: number, total?: number) => {
    waitFor(stage, 120_000);
    showStatus(read !== undefined && total ? stage + ' (' + Math.min(100, Math.floor(read / total * 100)) + '%)' : stage);
  };
  function waitFor(stage: string, milliseconds = 30_000): void {
    clearTimeout(timeout);
    timeout = setTimeout(() => {
      message = 'Timed out while ' + stage + '. Check Photos on the unlocked iPhone before retrying.';
      child.kill();
    }, milliseconds);
  }

  let complete = false;
  waitFor('starting the Windows deletion helper');
  try {
    const request = assets.map(({ name, size }) => Buffer.from(name, 'utf8').toString('hex') + '\t' + size);
    child.stdin.write(request.join('\r\n') + '\r\n\r\n');
    for (;;) {
      const { value: line, done } = await iterator.next();
      if (done) {
        const { code, signal } = await closed;
        if (!message) {
          const reason = typeof abort.signal.reason === 'string' ? abort.signal.reason : '';
          const exit = code === null ? signal : code === 0 ? '' : '0x' + (code >>> 0).toString(16);
          message = [
            reason || 'Windows stopped before confirming deletion.',
            lastStatus ? 'Last stage: ' + lastStatus + '.' : '',
            exit ? 'Helper exit: ' + exit + '.' : '',
            'Check Photos on the iPhone before retrying.',
          ].filter(Boolean).join(' ');
        }
        break;
      }
      if (!line.trim()) continue;
      const result = JSON.parse(line) as {
        id?: string; hashId?: string; stage?: string; done?: boolean; bytesRead?: number; bytesTotal?: number; error: string | null;
      };
      if (result.done) {
        complete = true;
        break;
      }
      if (result.stage) {
        if (result.stage.startsWith('reading ') || result.stage.startsWith('opening the matching file')) {
          reportReading(result.stage, result.bytesRead, result.bytesTotal);
        } else {
          waitFor(result.stage);
          showStatus(result.stage);
        }
      } else if (result.hashId) {
        const asset = assets[Number(result.hashId)];
        if (!asset) throw new Error('The Windows helper returned an unknown item.');
        const stage = 'reading the original ' + asset.name + ' from iPhone';
        reportReading(stage);
        let lastUpdate = 0;
        let hash = '';
        const releaseHashWait = new AbortController();
        try {
          abort.signal.throwIfAborted();
          hash = await Promise.race([
            hashOriginal(asset.id, abort.signal, (bytesRead) => {
              if (abort.signal.aborted) return;
              const now = Date.now();
              if (now - lastUpdate >= 1000) {
                lastUpdate = now;
                reportReading(stage, bytesRead, asset.size);
              }
            }),
            once(abort.signal, 'abort', { signal: releaseHashWait.signal }).then(() => {
              throw new Error('The Windows helper stopped.');
            }),
          ]);
        } catch (err) {
          hashErrors.set(asset.id, (err as Error).message);
        } finally {
          releaseHashWait.abort();
        }
        if (!abort.signal.aborted) {
          waitFor('waiting for Windows to verify ' + asset.id);
          child.stdin.write(hash + '\r\n');
        }
      } else if (result.id) {
        const asset = assets[Number(result.id)];
        if (!asset) throw new Error('The Windows helper returned an unknown item.');
        waitFor('waiting for the next Windows result');
        reported.set(asset.id, { id: asset.id, error: hashErrors.get(asset.id) ?? result.error });
      } else if (result.error) {
        message = lastStatus ? result.error + ' Stage: ' + lastStatus + '.' : result.error;
      }
    }
  } finally {
    clearTimeout(timeout);
    if (!complete && worker?.child === child) await closeDeleteSession();
  }

  return assets.map(({ id }) => reported.get(id) ?? {
    id,
    error: message ?? 'Windows did not report a result for this file. Check Photos on the iPhone before retrying.',
  });
}


/** Reads a video through AFC before any WPD session is opened for this batch. */
export async function hashVideoOriginal(
  pool: AfcPool,
  asset: Pick<Asset, 'id' | 'name' | 'size'>,
  signal: AbortSignal,
  onStatus: (status: string) => void,
): Promise<string> {
  const watchdog = new AbortController();
  const status = 'reading the original ' + asset.name + ' through AFC';
  let read = 0;
  let timer: NodeJS.Timeout | undefined;
  let nextUpdate = 0;
  const resetTimeout = () => {
    clearTimeout(timer);
    timer = setTimeout(() => watchdog.abort(new Error('Timed out while ' + status + '.')), 120_000);
  };
  const onDisconnect = () => watchdog.abort(signal.reason);
  signal.throwIfAborted();
  signal.addEventListener('abort', onDisconnect, { once: true });
  resetTimeout();
  try {
    onStatus(status);
    const original = pool.run((afc) => afc.withFile('/DCIM/' + asset.id, async (file) => {
      const hash = createHash('sha256');
      while (read < asset.size) {
        watchdog.signal.throwIfAborted();
        const chunk = await file.read(Math.min(256 * 1024, asset.size - read));
        watchdog.signal.throwIfAborted();
        if (!chunk.length || read + chunk.length > asset.size) {
          throw new Error('Could not read the entire original from the iPhone.');
        }
        hash.update(chunk);
        read += chunk.length;
        resetTimeout();
        if (Date.now() >= nextUpdate || read === asset.size) {
          onStatus(status + ' (' + Math.floor(read / asset.size * 100) + '%)');
          nextUpdate = Date.now() + 1000;
        }
      }
      // Confirm that AFC reached EOF at the size reported for this original.
      const extra = await file.read(1);
      if (extra.length) throw new Error('The original grew while it was being verified.');
      return hash.digest('hex');
    }));
    return await Promise.race([
      original,
      once(watchdog.signal, 'abort').then(() => { throw watchdog.signal.reason; }),
    ]);
  } catch (error) {
    const reason = error instanceof Error ? error.message : String(error);
    const percent = asset.size ? Math.floor(read / asset.size * 100) : 0;
    throw new Error(reason + ' Read ' + percent + '% of ' + asset.name + ' through AFC.');
  } finally {
    clearTimeout(timer);
    signal.removeEventListener('abort', onDisconnect);
    watchdog.abort();
  }
}
