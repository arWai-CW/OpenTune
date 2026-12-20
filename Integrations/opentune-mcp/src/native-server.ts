// SPDX-License-Identifier: AGPL-3.0-or-later
import { Server, type CallToolResult, type ListToolsResult } from '@modelcontextprotocol/server';
import { AdapterError } from './errors.js';
import { errorResult } from './server.js';

const nativeTools = new Set([
  'list_tracks', 'get_notes', 'get_original_f0', 'get_corrected_f0', 'get_reference', 'get_inst',
  'get_time_handles', 'get_cleanup_regions', 'check', 'edit_notes', 'edit_clip', 'edit_history',
]);

export function createNativeServer(port: number) {
  const endpoint = `http://127.0.0.1:${port}/mcp`;
  const server = new Server({ name: 'opentune-mcp', version: '0.1.0' }, {
    capabilities: { tools: {} },
    instructions: 'Call list_tracks first. Times are on the editor timeline. Enable Allow edits in OpenTune Preferences → MCP to edit. '
      + 'Read current revisions before writing. If a request may have completed, read back before retrying.',
  });
  let nextId = 0;
  async function call<T>(method: string, params: object, signal: AbortSignal): Promise<T> {
    const id = ++nextId;
    const body = JSON.stringify({ jsonrpc: '2.0', id, method, params });
    if (Buffer.byteLength(body) > 32768)
      throw new AdapterError('native_request_too_large', 'OpenTune accepts up to 32768 bytes per request.');
    let response: Response;
    try {
      response = await fetch(endpoint, {
        method: 'POST', body, redirect: 'error',
        headers: { 'Content-Type': 'application/json', Accept: 'application/json, text/event-stream' },
        signal: AbortSignal.any([signal, AbortSignal.timeout(15000)]),
      });
    } catch {
      throw new AdapterError('native_unavailable',
        'Could not reach OpenTune. Check its MCP preference and port. Read back before retrying an edit.', 'unknown');
    }
    if (!response.ok)
      throw new AdapterError('native_http_error', `OpenTune MCP returned HTTP ${response.status}.`, 'unknown');
    const envelope = await response.json().catch(() => null) as {
      jsonrpc?: string; id?: number; error?: { message?: string }; result?: T;
    } | null;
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
