// SPDX-License-Identifier: AGPL-3.0-or-later
import assert from 'node:assert/strict';
import { createServer } from 'node:http';
import { once } from 'node:events';
import { fileURLToPath } from 'node:url';
import { test } from 'node:test';
import { Client } from '@modelcontextprotocol/client';
import { StdioClientTransport } from '@modelcontextprotocol/client/stdio';

const main = fileURLToPath(new URL('./dist/main.js', import.meta.url));
const reads = ['list_tracks', 'get_notes', 'get_original_f0', 'get_corrected_f0', 'get_reference', 'get_inst',
  'get_time_handles', 'get_cleanup_regions', 'check'].map(name => ({ name, inputSchema: { type: 'object' } }));
const edits = ['edit_notes', 'edit_clip', 'edit_history'].map(name => ({ name, inputSchema: {
  type: 'object',
  oneOf: [{ properties: { op: { const: 'draw_pitch' } } }, { properties: { op: { const: 'draw_note' } } }],
} }));

test('native mode forwards schemas, arguments and edit gating over stdio', async t => {
  let allowed = false;
  const calls = [];
  const upstream = createServer(async (req, res) => {
    assert.equal(req.url, '/mcp');
    assert.equal(req.method, 'POST');
    const chunks = [];
    for await (const chunk of req) chunks.push(chunk);
    const { id, method, params } = JSON.parse(Buffer.concat(chunks).toString());
    let result;
    if (method === 'tools/list') {
      result = { tools: [...reads, ...(allowed ? edits : []), { name: 'align', inputSchema: { type: 'object' } }] };
    } else {
      assert.equal(method, 'tools/call');
      calls.push(params);
      const isError = !allowed && edits.some(tool => tool.name === params.name);
      result = isError ? { isError, content: [{ type: 'text', text: 'Enable Allow edits.' }] } :
        { content: [{ type: 'text', text: 'ok' }], structuredContent: { ...params.arguments, changed: true } };
    }
    res.writeHead(200, { 'Content-Type': 'application/json' }).end(JSON.stringify({ jsonrpc: '2.0', id, result }));
  });
  upstream.listen(0, '127.0.0.1');
  await once(upstream, 'listening');
  const client = new Client({ name: 'test', version: '1.0.0' });
  t.after(async () => { await client.close(); await new Promise(resolve => upstream.close(resolve)); });
  await client.connect(new StdioClientTransport({
    command: process.execPath, args: [main, '--native-port', String(upstream.address().port)],
  }));
  assert.deepEqual((await client.listTools()).tools, reads);
  const args = { op: 'draw_pitch', clipId: 'vocal', editRevision: 'opaque:revision',
    startSeconds: 1.25, endSeconds: 2, points: [{ timeSeconds: 1.25, pitchHz: 440 }, { timeSeconds: 2, pitchHz: 450 }] };
  assert.equal((await client.callTool({ name: 'edit_clip', arguments: args })).isError, true);
  allowed = true;
  assert.deepEqual((await client.listTools()).tools, [...reads, ...edits]);
  const result = await client.callTool({ name: 'edit_clip', arguments: args });
  assert.deepEqual(result.structuredContent, { ...args, changed: true });
  assert.equal((await client.callTool({ name: 'align' })).isError, true);
  assert.deepEqual(calls, [{ name: 'edit_clip', arguments: args }, { name: 'edit_clip', arguments: args }]);
});

test('default mode still lists the discovery tool and Control API tools', async t => {
  const client = new Client({ name: 'test', version: '1.0.0' });
  t.after(() => client.close());
  await client.connect(new StdioClientTransport({ command: process.execPath, args: [main] }));
  const names = (await client.listTools()).tools.map(tool => tool.name);
  assert.ok(names.includes('instances_list'));
  assert.ok(names.includes('content_edit_notes'));
  assert.ok(!names.includes('edit_clip'));
});
