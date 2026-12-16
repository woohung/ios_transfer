import { spawn } from 'node:child_process';
import type { Asset } from '../../shared/types';

// Windows PowerShell projects WinRT async operations through AsTask.
const script = String.raw`
$ErrorActionPreference = 'Stop'
[Console]::InputEncoding = [Text.Encoding]::UTF8
[Console]::OutputEncoding = [Text.Encoding]::UTF8
Add-Type -AssemblyName System.Runtime.WindowsRuntime
$storage = [Windows.Devices.Portable.StorageDevice, Windows.Devices.Portable, ContentType=WindowsRuntime]
$devices = [Windows.Devices.Enumeration.DeviceInformation, Windows.Devices.Enumeration, ContentType=WindowsRuntime]
$collection = [Windows.Devices.Enumeration.DeviceInformationCollection, Windows.Devices.Enumeration, ContentType=WindowsRuntime]
$folderType = [Windows.Storage.StorageFolder, Windows.Storage, ContentType=WindowsRuntime]
$fileType = [Windows.Storage.StorageFile, Windows.Storage, ContentType=WindowsRuntime]
$propertiesType = [Windows.Storage.FileProperties.BasicProperties, Windows.Storage, ContentType=WindowsRuntime]
$permanent = [Windows.Storage.StorageDeleteOption, Windows.Storage, ContentType=WindowsRuntime]::PermanentDelete

$methods = [System.WindowsRuntimeSystemExtensions].GetMethods()
$asOperation = $methods | Where-Object {
  $_.Name -eq 'AsTask' -and $_.IsGenericMethod -and $_.GetParameters().Count -eq 1 -and
    $_.GetParameters()[0].ParameterType.Name -like 'IAsyncOperation?1'
}
$asAction = $methods | Where-Object {
  $_.Name -eq 'AsTask' -and -not $_.IsGenericMethod -and $_.GetParameters().Count -eq 1
}
function Wait-Operation($operation, [Type]$type) {
  $task = $asOperation.MakeGenericMethod($type).Invoke($null, @($operation))
  return ,($task.GetAwaiter().GetResult())
}

$request = [Console]::ReadLine() | ConvertFrom-Json
$serial = $request.udid.Replace('-', '')
$attached = Wait-Operation ($devices::FindAllAsync($storage::GetDeviceSelector())) $collection
$matches = @($attached | Where-Object {
  $parts = $_.Id.Split('#')
  $parts.Count -ge 3 -and $parts[1] -match '^VID_05AC&' -and
    $parts[2].Replace('-', '') -eq $serial
})
if ($matches.Count -ne 1) {
  throw 'Windows could not identify this iPhone. Unlock it, reconnect it by USB, and check File Explorer.'
}

$root = $storage::FromId($matches[0].Id)
# Depending on the driver, the storage root itself can be Internal Storage.
foreach ($name in @('Internal Storage', 'DCIM')) {
  try {
    $root = Wait-Operation ($root.GetFolderAsync($name)) $folderType
  } catch {
    # Exact camera-folder lookup below also handles providers without these wrappers.
  }
}

$folders = @{}
foreach ($asset in $request.assets) {
  $message = $null
  try {
    if (-not $folders.ContainsKey($asset.folder)) {
      $folders[$asset.folder] = Wait-Operation ($root.GetFolderAsync($asset.folder)) $folderType
    }
    $file = Wait-Operation ($folders[$asset.folder].GetFileAsync($asset.name)) $fileType
    $properties = Wait-Operation ($file.GetBasicPropertiesAsync()) $propertiesType
    if ($properties.Size -ne $asset.size) {
      throw 'Windows reports a different file size. Check the iPhone transfer format and refresh the library.'
    }
    $task = $asAction.Invoke($null, @($file.DeleteAsync($permanent)))
    [void]$task.GetAwaiter().GetResult()
  } catch {
    $message = $_.Exception.GetBaseException().Message
  }
  [Console]::WriteLine((@{ id = $asset.id; error = $message } | ConvertTo-Json -Compress))
}
`;

interface DeleteResult {
  id: string;
  error: string | null;
}

export async function deleteFromPhotos(
  udid: string,
  assets: Array<Pick<Asset, 'id' | 'folder' | 'name' | 'size'>>,
): Promise<DeleteResult[]> {
  if (process.platform !== 'win32') {
    throw new Error('Deleting from this app requires Windows. You can delete items in Photos on the iPhone.');
  }

  const child = spawn(
    'powershell.exe',
    [
      '-NoProfile', '-NonInteractive', '-OutputFormat', 'Text',
      '-EncodedCommand', Buffer.from(script, 'utf16le').toString('base64'),
    ],
    { windowsHide: true },
  );
  const { stdout, stderr } = await new Promise<{ stdout: string; stderr: string }>((resolve, reject) => {
    let stdout = '';
    let stderr = '';
    child.stdout.setEncoding('utf8').on('data', (chunk: string) => { stdout += chunk; });
    child.stderr.setEncoding('utf8').on('data', (chunk: string) => { stderr += chunk; });
    child.on('error', reject);
    child.on('close', () => resolve({ stdout, stderr }));
    child.stdin.on('error', (err: NodeJS.ErrnoException) => {
      if (err.code !== 'EPIPE') reject(err);
    });
    child.stdin.end(JSON.stringify({ udid, assets }) + '\n');
  });

  // Keep confirmed results even if the helper exits partway through a batch.
  const reported = new Map<string, DeleteResult>();
  for (const line of stdout.split(/\r?\n/)) {
    if (!line.trim()) continue;
    const result = JSON.parse(line) as DeleteResult;
    reported.set(result.id, result);
  }
  const message = stderr.trim() || 'Windows did not confirm deletion. Check Photos on the iPhone.';
  return assets.map(({ id }) => reported.get(id) ?? { id, error: message });
}
