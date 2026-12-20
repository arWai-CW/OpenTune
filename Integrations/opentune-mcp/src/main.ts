#!/usr/bin/env node
// SPDX-License-Identifier: AGPL-3.0-or-later
import { parseArgs } from 'node:util';
import { serveStdio } from '@modelcontextprotocol/server/stdio';
import { Discovery, discoveryDirectory } from './discovery.js';
import { OtcpClient } from './otcp-client.js';
import { createNativeServer } from './native-server.js';
import { createServer } from './server.js';

try {
  const { values } = parseArgs({ options: {
    'discovery-dir': { type: 'string' }, 'native-port': { type: 'string' }, help: { type: 'boolean' },
  } });
  if (values.help) {
    process.stderr.write('Usage: opentune-mcp [--discovery-dir <absolute-directory> | --native-port <port>]\n'
      + 'Node 24+, MCP stdio. Use the local OpenTune Control API (default) or native MCP on 127.0.0.1.\n');
  } else if (values['native-port'] !== undefined) {
    const port = Number(values['native-port']);
    if (values['discovery-dir'] !== undefined || !/^\d+$/.test(values['native-port']) || port < 1 || port > 65535)
      throw new Error('Use a single native MCP port.');
    const handle = serveStdio(() => createNativeServer(port), {
      onerror: () => process.stderr.write('opentune-mcp: MCP transport error\n'),
    });
    const close = () => { void handle.close(); };
    process.stdin.once('end', close);
    process.once('SIGINT', close);
    process.once('SIGTERM', close);
  } else {
    const discovery = new Discovery(discoveryDirectory(values['discovery-dir']));
    const client = new OtcpClient(discovery);
    const handle = serveStdio(() => createServer(discovery, client), {
      onerror: () => process.stderr.write('opentune-mcp: MCP transport error\n'),
    });
    const close = () => { client.close(); void handle.close(); };
    process.stdin.once('end', close);
    process.once('SIGINT', close);
    process.once('SIGTERM', close);
  }
} catch {
  process.stderr.write('opentune-mcp: startup failed; see --help for valid options.\n');
  process.exitCode = 1;
}
