#!/usr/bin/env node
/**
 * Chapter 1 from pm-pics vfs-basic.e2e.test.ts, driven through pm-vfs.
 * Auth headers are gone. Home without --user still reports auth_required.
 * Range requests use `get --range` instead of an HTTP Range header.
 */
import { mkdtempSync, mkdirSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { createAssert, finish, requireExe, run } from './commons.mjs';

const checks = requireExe(createAssert());
const { assert } = checks;

const root = mkdtempSync(join(tmpdir(), 'pm-vfs-basic-'));
const ch1 = join(root, 'ch1');
const storage = join(root, 'storage');
mkdirSync(ch1, { recursive: true });
mkdirSync(storage, { recursive: true });
writeFileSync(join(ch1, 'vfs-settings.json'), '{}\n');
writeFileSync(join(ch1, 'hello.txt'), 'hello world');
writeFileSync(join(ch1, 'data.json'), '{"key": "value"}');
mkdirSync(join(ch1, 'sub'));
writeFileSync(join(ch1, 'sub', 'inner.txt'), 'inner content');
writeFileSync(join(ch1, '.hidden-file'), 'should be excluded');
mkdirSync(join(ch1, 'secret'));
writeFileSync(join(ch1, 'secret', 'classified.txt'), 'do not show');
writeFileSync(join(ch1, '.gitignore'), 'secret\n');
writeFileSync(join(ch1, 'large.txt'), 'ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789'.repeat(100));
const cfg = join(root, 'vfs.json');
writeFileSync(cfg, JSON.stringify([
  { name: 'root', type: 'fs', path: storage },
  { name: 'ch1', type: 'fs', path: ch1 },
]));

function vfs(args) {
  return run(['--config', cfg, ...args]);
}
function names(r) {
  return (r.json?.entries || []).map((e) => e.name);
}

const mounts = vfs(['mounts']);
assert(mounts.status === 0, 'mounts exits 0');
assert(mounts.json.mounts.some((m) => m.name === 'ch1'), 'ch1 is listed');
assert(mounts.json.mounts.every((m) => m.path === undefined && m.type === undefined), 'mount objects are name only');

const top = vfs(['ls', 'ch1']);
assert(names(top).includes('hello.txt') && names(top).includes('data.json') && names(top).includes('sub'), 'ls root names');
const sub = vfs(['ls', 'ch1', 'sub']);
assert(names(sub).includes('inner.txt'), 'ls subfolder');

const glob = vfs(['ls', 'ch1', '--glob', '*.json']);
assert(glob.status === 0 && names(glob).includes('data.json') && names(glob).every((n) => n.endsWith('.json')), 'glob *.json');

const page1 = vfs(['ls', 'ch1', '--limit', '2']);
assert(page1.status === 0 && names(page1).length === 2 && page1.json?.next, 'ls page has next');
const page2 = vfs(['ls', 'ch1', '--limit', '2', '--after', page1.json.next]);
assert(page2.status === 0 && names(page2).length >= 1, 'ls page continues after cursor');
assert(names(page2).every((n) => n > page1.json.next), 'ls page2 names are after the cursor');
const allNames = [...names(page1), ...names(page2)];
assert(new Set(allNames).size === allNames.length, 'ls pages do not overlap');

const missingMount = vfs(['ls', 'nonexistent-mount-xyz']);
assert(missingMount.status !== 0 && missingMount.json?.status === 404, 'unknown mount is 404');
const missingDir = vfs(['ls', 'ch1', 'no-such-dir-xyz']);
assert(missingDir.json?.status === 404, 'missing dir is 404');

const read = vfs(['read', 'ch1', 'hello.txt']);
assert(read.status === 0 && read.json?.text === 'hello world', 'read text');
const got = vfs(['get', 'ch1', 'hello.txt']);
assert(got.status === 0 && String(got.json?.mime || '').includes('text/plain') && got.json?.acceptRanges === 'bytes', 'get text/plain');
const json = vfs(['get', 'ch1', 'data.json']);
assert(String(json.json?.mime || '').includes('application/json'), 'json mime');
const missingFile = vfs(['get', 'ch1', 'no-such-file.txt']);
assert(missingFile.json?.status === 404, 'missing file is 404');
const dirGet = vfs(['get', 'ch1', 'sub']);
assert(dirGet.json?.status === 400, 'get on a directory is 400');

const st = vfs(['stat', 'ch1', 'hello.txt']);
assert(st.status === 0 && st.json?.name === 'hello.txt' && st.json.size > 0 && st.json.mtime !== undefined, 'stat file');

assert(!names(top).includes('vfs-settings.json'), 'vfs-settings.json is hidden');
assert(names(top).includes('secret'), 'ordinary browsing does not apply .gitignore');
assert(names(top).includes('.gitignore') && names(top).includes('.hidden-file'), 'ordinary dot names are listed');
const star = vfs(['ls', 'ch1', '--glob', '*']);
assert(names(star).includes('.gitignore') && names(star).includes('.hidden-file') && !names(star).includes('vfs-settings.json'), 'glob * lists ordinary dot names and still hides defaults');
const denied = vfs(['read', 'ch1', 'vfs-settings.json']);
assert(denied.json?.status === 403, 'reading vfs-settings.json is 403');

writeFileSync(join(ch1, 'empty.txt'), '');
const emptyGet = vfs(['get', 'ch1', 'empty.txt']);
assert(emptyGet.status === 0 && emptyGet.json?.status === 200 && emptyGet.json?.contentLength === 0 && emptyGet.json?.body === '', `empty file get (got ${emptyGet.stdout})`);

const touched = vfs(['touch', 'ch1', 'brand-new.txt']);
assert(touched.status === 0 && touched.json?.name === 'brand-new.txt' && touched.json?.size === 0, `touch creates empty (got ${touched.stdout})`);
writeFileSync(join(ch1, 'keep.txt'), 'do-not-truncate');
const retouch = vfs(['touch', 'ch1', 'keep.txt']);
assert(retouch.status === 0, 'touch existing exits 0');
const kept = vfs(['read', 'ch1', 'keep.txt']);
assert(kept.status === 0 && kept.json?.text === 'do-not-truncate', 'touch does not truncate');

const rootRm = vfs(['rm', 'ch1', '']);
assert(rootRm.status !== 0, 'refuse delete of mount root via empty path');
const moved = vfs(['mv', 'ch1', 'keep.txt', 'ch1', 'kept.txt']);
assert(moved.status === 0 && moved.json?.name === 'kept.txt', `mv rename (got ${moved.stdout})`);
assert(vfs(['read', 'ch1', 'kept.txt']).json?.text === 'do-not-truncate', 'mv keeps contents');
const clash = vfs(['mv', 'ch1', 'kept.txt', 'ch1', 'hello.txt']);
assert(clash.status !== 0 && clash.json?.status === 409, `mv no-replace (got ${clash.stdout})`);

const part = vfs(['get', 'ch1', 'large.txt', '--range', 'bytes=10-19']);
assert(part.json?.status === 206 && part.json?.contentRange === 'bytes 10-19/3600' && part.json?.contentLength === 10 && part.json?.body === 'KLMNOPQRST', `range 10-19 (got ${part.stdout})`);
const suffix = vfs(['get', 'ch1', 'large.txt', '--range', 'bytes=-10']);
assert(suffix.json?.status === 206 && suffix.json?.contentLength === 10, 'suffix range');
const oob = vfs(['get', 'ch1', 'large.txt', '--range', 'bytes=5000-6000']);
assert(oob.json?.status === 416 && oob.json?.contentRange === 'bytes */3600', `416 range (got ${oob.stdout})`);

const home = vfs(['ls', 'home']);
assert(home.json?.status === 401 && home.json?.code === 'auth_required', 'home without a user is 401');

rmSync(root, { recursive: true, force: true });
finish(checks);
