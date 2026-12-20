// SPDX-License-Identifier: AGPL-3.0-or-later
import { Agent, request, type IncomingMessage } from 'node:http';
import { Server, type CallToolResult, type ListToolsResult } from '@modelcontextprotocol/server';
import { AdapterError } from './errors.js';
import { errorResult } from './server.js';

const nativeTools = new Set([
  'list_tracks', 'get_notes', 'get_original_f0', 'get_corrected_f0', 'get_reference', 'get_inst',
  'get_time_handles', 'get_cleanup_regions', 'check', 'edit_notes', 'edit_clip', 'edit_history',
]);
const directAgent = new Agent({ keepAlive: false });

export function createNativeServer(port: number) {
  const server = new Server({ name: 'opentune-mcp', version: '0.1.0' }, {
    capabilities: { tools: {} },
    instructions: 'Call list_tracks first. Times are on the editor timeline. Enable Allow edits in OpenTune Preferences → MCP to edit. '
      + 'Read current revisions before writing. If a request may have completed, read back before retrying.',
  });
  let nextId = 0;
  async function call<T>(method: string, params: object, signal: AbortSignal): Promise<T> {
    const id = ++nextId;
    const body = JSON.stringify({ jsonrpc: '2.0', id, method, params });
    const contentLength = Buffer.byteLength(body);
    if (contentLength > 32768)
      throw new AdapterError('native_request_too_large', 'OpenTune accepts up to 32768 bytes per request.');
    let response: IncomingMessage;
    try {
      response = await new Promise<IncomingMessage>((resolve, reject) => {
        const req = request({
          hostname: '127.0.0.1', port, path: '/mcp', method: 'POST', agent: directAgent,
          headers: { 'Content-Type': 'application/json', 'Content-Length': contentLength },
          signal: AbortSignal.any([signal, AbortSignal.timeout(15000)]),
        }, resolve);
        req.once('error', reject);
        req.end(body);
      });
    } catch {
      throw new AdapterError('native_unavailable',
        'Could not reach OpenTune. Check its MCP preference and port. Read back before retrying an edit.', 'unknown');
    }
    const status = response.statusCode ?? 0;
    if (status < 200 || status >= 300) {
      response.destroy();
      throw new AdapterError('native_http_error', `OpenTune MCP returned HTTP ${status}.`, 'unknown');
    }
    let envelope: {
      jsonrpc?: string; id?: number; error?: { message?: string }; result?: T;
    } | null = null;
    try {
      const chunks: Buffer[] = [];
      for await (const chunk of response) chunks.push(chunk);
      envelope = JSON.parse(Buffer.concat(chunks).toString('utf8'));
    } catch {
      throw new AdapterError('native_rpc_error', 'Invalid response from OpenTune MCP.', 'unknown');
    }
    if (envelope?.jsonrpc !== '2.0' || envelope.id !== id || !envelope.result) {
      throw new AdapterError('native_rpc_error', envelope?.error?.message ?? 'Invalid response from OpenTune MCP.', 'unknown');
    }
    return envelope.result;
  }

  server.setRequestHandler('tools/list', async (_request, ctx) => {
    const result = await call<ListToolsResult>('tools/list', {}, ctx.mcpReq.signal);
    return { ...result, tools: result.tools.filter(tool => nativeTools.has(tool.name)) };
  });
  server.setRequestHandler('tools/call', async (request, ctx) => {
    try {
      if (!nativeTools.has(request.params.name))
        throw new AdapterError('unknown_native_tool', 'Unknown OpenTune MCP tool.');
      const { name, arguments: args } = request.params;
      return await call<CallToolResult>('tools/call', { name, arguments: args ?? {} }, ctx.mcpReq.signal);
    } catch (error) {
      return errorResult(error);
    }
  });
  return server;
}
