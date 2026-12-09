import test, { before, after } from 'node:test';
import assert from 'node:assert/strict';
import { once } from 'node:events';
import { createApp } from '../app.js';
import pool from '../config/database.js';
import { hashToken, csrfToken } from '../security/session.js';

const originalQuery = pool.query;
const token = 'b'.repeat(64);
const user = { sid: 'viewer-1', nama: 'Viewer', role: 'ADMIN', rfid_uid: 'ABC' };
let server, base;
before(async () => {
  process.env.NODE_ENV = 'test';
  process.env.FRONTEND_URL = 'http://localhost:3000';
  pool.query = async (sql, params = []) => {
    if (sql.includes('FROM web_sessions s JOIN users')) return [params[0] === hashToken(token) ? [user] : []];
    return [[]];
  };
  server = createApp().listen(0, '127.0.0.1');
  await once(server, 'listening');
  base = `http://127.0.0.1:${server.address().port}`;
});
after(async () => { await new Promise(resolve => server.close(resolve)); pool.query = originalQuery; await pool.end(); });
const headers = { Cookie: `eloto_session=${token}`, 'X-CSRF-Token': csrfToken(token) };

test('a long personnel list of photos cannot exhaust the dashboard data quota (HTTP 429)', async () => {
  // Lebih dari kuota data 300/menit, seperti halaman daftar ratusan personel.
  for (let start = 0; start < 320; start += 40) {
    const batch = Array.from({ length: 40 }, (_, i) => fetch(`${base}/api/users/photo/${String(start + i).padStart(10, '0')}`, { headers }));
    for (const res of await Promise.all(batch)) { assert.notEqual(res.status, 429); await res.arrayBuffer(); }
  }
  const data = await fetch(`${base}/api/users`, { headers });
  assert.notEqual(data.status, 429);
});

test('photo responses may be cached briefly so page changes do not refetch every avatar', async () => {
  const res = await fetch(`${base}/api/users/photo/0000157279`, { headers });
  assert.equal(res.status, 404);
  assert.equal(res.headers.get('cache-control'), 'private, max-age=60');
  const data = await fetch(`${base}/api/users`, { headers });
  assert.equal(data.headers.get('cache-control'), 'no-store');
});
