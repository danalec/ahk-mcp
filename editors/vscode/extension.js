'use strict';

const fs = require('fs');
const path = require('path');
const http = require('http');
const { execFile } = require('child_process');
const vscode = require('vscode');

function liveHubJsonPath() {
  const localApp = process.env.LOCALAPPDATA || process.env.XDG_RUNTIME_DIR || require('os').tmpdir();
  return path.join(localApp, 'ahk-mcp', 'live-hub.json');
}

function readLiveHub() {
  try {
    const raw = fs.readFileSync(liveHubJsonPath(), 'utf8');
    return JSON.parse(raw);
  } catch {
    return null;
  }
}

function httpGetJson(urlStr, timeoutMs = 2000) {
  return new Promise((resolve, reject) => {
    const req = http.get(urlStr, { timeout: timeoutMs }, (res) => {
      let data = '';
      res.setEncoding('utf8');
      res.on('data', (ch) => { data += ch; });
      res.on('end', () => {
        try {
          resolve(JSON.parse(data));
        } catch (err) {
          reject(err);
        }
      });
    });
    req.on('error', reject);
    req.on('timeout', () => { req.destroy(new Error('HTTP timeout')); });
  });
}

function resolveAhkMcpExe(configPath) {
  if (configPath && fs.existsSync(configPath)) return configPath;
  const setting = vscode.workspace.getConfiguration('ahkMcp').get('executablePath', '');
  if (setting && fs.existsSync(setting)) return setting;

  const folders = vscode.workspace.workspaceFolders || [];
  for (const wf of folders) {
    const cand = path.join(wf.uri.fsPath, 'bin', 'ahk-mcp.exe');
    if (fs.existsSync(cand)) return cand;
  }
  const bundled = path.resolve(__dirname, '..', '..', 'bin', 'ahk-mcp.exe');
  if (fs.existsSync(bundled)) return bundled;
  return 'ahk-mcp.exe';
}

function listProcessesFallback() {
  return new Promise((resolve) => {
    const ps = 'Get-CimInstance Win32_Process | Where-Object { $_.Name -match "^(AutoHotkey|ahk)" -and $_.Name -notmatch "^ahk-mcp" } | Select-Object ProcessId,Name,CommandLine | ConvertTo-Json -Compress';
    execFile('powershell.exe', ['-NoProfile', '-Command', ps], { timeout: 4000 }, (err, stdout) => {
      if (err || !stdout || !stdout.trim()) return resolve([]);
      try {
        const parsed = JSON.parse(stdout.trim());
        const arr = Array.isArray(parsed) ? parsed : [parsed];
        resolve(arr.map((p) => ({
          pid: Number(p.ProcessId || 0),
          name: String(p.Name || 'AutoHotkey.exe'),
          detail: String(p.CommandLine || '')
        })).filter((p) => p.pid > 0));
      } catch {
        resolve([]);
      }
    });
  });
}

class AhkMcpConfigurationProvider {
  resolveDebugConfiguration(folder, config) {
    if (!config.type && !config.request && !config.name) {
      const editor = vscode.window.activeTextEditor;
      if (editor && /\.ahk2?$/i.test(editor.document.fileName)) {
        config.type = 'ahk-mcp';
        config.name = 'AHK: Launch Current Script';
        config.request = 'launch';
        config.program = '${file}';
        config.stopOnEntry = false;
        config.suppressDialogs = true;
        config.trace = true;
      }
    }
    return config;
  }
}

class AhkMcpDescriptorFactory {
  createDebugAdapterDescriptor(session) {
    const cfg = session.configuration || {};
    if (cfg.coDebug || cfg.sessionId || cfg.dapPort) {
      const hub = readLiveHub();
      const port = Number(cfg.dapPort || (hub && hub.dapPort) || 4711);
      return new vscode.DebugAdapterServer(port, '127.0.0.1');
    }
    const exe = resolveAhkMcpExe(cfg.ahkMcpPath);
    return new vscode.DebugAdapterExecutable(exe, ['--dap']);
  }
}

function activate(context) {
  context.subscriptions.push(
    vscode.debug.registerDebugConfigurationProvider('ahk-mcp', new AhkMcpConfigurationProvider()),
    vscode.debug.registerDebugAdapterDescriptorFactory('ahk-mcp', new AhkMcpDescriptorFactory())
  );

  context.subscriptions.push(
    vscode.commands.registerCommand('ahk-mcp.pickProcess', async () => {
      let items = [];
      const hub = readLiveHub();
      if (hub && hub.uiUrl) {
        try {
          const data = await httpGetJson(`${hub.uiUrl}/api/sessions`);
          if (Array.isArray(data.processes)) {
            items = data.processes.map((p) => ({
              label: `${p.name} (PID ${p.pid}, ${p.bits}-bit)`,
              description: p.windowTitle || '',
              detail: p.path || '',
              pid: String(p.pid)
            }));
          }
        } catch {}
      }
      if (!items.length) {
        const psList = await listProcessesFallback();
        items = psList.map((p) => ({
          label: `${p.name} (PID ${p.pid})`,
          detail: p.detail,
          pid: String(p.pid)
        }));
      }
      if (!items.length) {
        return vscode.window.showInputBox({ prompt: 'Enter AutoHotkey Process ID (PID)' });
      }
      const picked = await vscode.window.showQuickPick(items, { placeHolder: 'Select running AutoHotkey process to attach' });
      return picked ? picked.pid : undefined;
    })
  );

  context.subscriptions.push(
    vscode.commands.registerCommand('ahk-mcp.pickSession', async () => {
      const hub = readLiveHub();
      if (!hub || !hub.uiUrl) {
        vscode.window.showWarningMessage('No live ahk-mcp --co-debug / --ui hub detected in live-hub.json.');
        return undefined;
      }
      try {
        const data = await httpGetJson(`${hub.uiUrl}/api/sessions`);
        const sessions = Array.isArray(data.sessions) ? data.sessions : [];
        if (!sessions.length) {
          vscode.window.showInformationMessage('Hub is running, but no active debug sessions exist yet.');
          return undefined;
        }
        const picked = await vscode.window.showQuickPick(
          sessions.map((s) => ({
            label: `${s.sessionId} [${s.interpreter} • ${s.state}]`,
            description: `PID ${s.pid}`,
            detail: s.script || '',
            sid: s.sessionId
          })),
          { placeHolder: 'Select live AI/MCP debug session for Co-Debugging' }
        );
        return picked ? picked.sid : undefined;
      } catch (err) {
        vscode.window.showErrorMessage(`Failed to query live hub: ${err.message}`);
        return undefined;
      }
    })
  );

  context.subscriptions.push(
    vscode.commands.registerCommand('ahk-mcp.openLiveUi', async () => {
      const hub = readLiveHub();
      if (!hub || !hub.uiUrl) {
        vscode.window.showWarningMessage('No live ahk-mcp --ui / --co-debug hub found. Start ahk-mcp with --co-debug or call debug_ui(start).');
        return;
      }
      await vscode.env.openExternal(vscode.Uri.parse(hub.uiUrl));
    })
  );

  let hooksBlocked = true;
  context.subscriptions.push(
    vscode.commands.registerCommand('ahk-mcp.toggleHooks', async () => {
      const sess = vscode.debug.activeDebugSession;
      if (!sess || sess.type !== 'ahk-mcp') {
        vscode.window.showWarningMessage('Start an ahk-mcp debug session first.');
        return;
      }
      hooksBlocked = !hooksBlocked;
      const res = await sess.customRequest('ahk/toggleHooks', { enabled: !hooksBlocked });
      vscode.window.showInformationMessage(`AHK-MCP hooks: ${JSON.stringify(res)}`);
    })
  );

  context.subscriptions.push(
    vscode.commands.registerCommand('ahk-mcp.reclaimHooks', async () => {
      const sess = vscode.debug.activeDebugSession;
      if (!sess || sess.type !== 'ahk-mcp') return;
      const res = await sess.customRequest('ahk/keyHistory', { action: 'reclaim_hooks' });
      vscode.window.showInformationMessage(`AHK-MCP hooks reclaimed: ${JSON.stringify(res)}`);
    })
  );

  context.subscriptions.push(
    vscode.commands.registerCommand('ahk-mcp.exportTraceHtml', async () => {
      const sess = vscode.debug.activeDebugSession;
      if (!sess || sess.type !== 'ahk-mcp') return;
      const res = await sess.customRequest('ahk/exportTrace', { format: 'html' });
      if (res && res.path) {
        const choice = await vscode.window.showInformationMessage(`Exported Time-Travel HTML: ${res.path}`, 'Open in Browser');
        if (choice === 'Open in Browser') {
          await vscode.env.openExternal(vscode.Uri.file(res.path));
        }
      }
    })
  );
}

function deactivate() {}

module.exports = { activate, deactivate };
