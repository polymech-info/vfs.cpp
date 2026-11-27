#!/usr/bin/env node
/**
 * Authorization, root protection, empty reads, and mutation hardening.
 */
import { existsSync, mkdtempSync, mkdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { createAssert, finish, requireExe, run } from './commons.mjs';

const checks = requireExe(createAssert());
const { assert } = checks;

const root = mkdtempSync(join(tmpdir(), 'pm-vfs-hard-'));
const storage = join(root, 'storage');
const box = join(root, 'box');
mkdirSync(join(storage, 'alice'), { recursive: true });
mkdirSync(join(storage, 'bob'), { recursive: true });
mkdirSync(box);
writeFileSync(join(storage, 'alice', 'a.txt'), 'alice-data');
writeFileSync(join(storage, 'bob', 'b.txt'), 'bob-data');
writeFileSync(join(box, 'note.txt'), 'hello');
writeFileSync(join(root, 'vfs.json'), JSON.stringify([
  { name: 'root', type: 'fs', path: storage },
  { name: 'box', type: 'fs', path: box },
]));

const cfg = join(root, 'vfs.json');
function vfs(args, env) {
  return run(['--config', cfg, ...args], { env });
}

const bareRoot = vfs(['ls', 'root']);
assert(bareRoot.status !== 0 && bareRoot.json?.status === 403, `bare root mount is forbidden (got ${bareRoot.stdout})`);

const homeAuth = vfs(['ls', 'home']);
assert(homeAuth.json?.status === 401 && homeAuth.json?.code === 'auth_required', 'home without --user is 401');

const aliceHome = vfs(['--user', 'alice', 'ls', 'home']);
assert(aliceHome.status === 0 && (aliceHome.json?.entries || []).some((e) => e.name === 'a.txt'), 'alice lists her home');

const aliceRead = vfs(['--user', 'alice', 'read', 'home', 'a.txt']);
assert(aliceRead.status === 0 && aliceRead.json?.text === 'alice-data', 'alice reads her file');

const cross = vfs(['--user', 'alice', 'read', 'user:bob', 'b.txt']);
assert(cross.status !== 0 && cross.json?.status === 403, `cross-user read is forbidden (got ${cross.stdout})`);

const badUid = vfs(['--user', 'alice', 'ls', 'user:../bob']);
assert(badUid.status !== 0, 'traversal user id is rejected');

const adminId = 'alice';
const adminCross = vfs(['--user', 'alice', 'read', 'user:bob', 'b.txt'], { DEFAULT_ADMIN_ID: adminId });
assert(adminCross.status === 0 && adminCross.json?.text === 'bob-data', 'default admin may read other users');

writeFileSync(join(box, 'empty.bin'), '');
const empty = vfs(['get', 'box', 'empty.bin']);
assert(empty.status === 0 && empty.json?.contentLength === 0 && empty.json?.body === '', 'empty buffered get succeeds');

const touchNew = vfs(['touch', 'box', 'fresh.txt']);
assert(touchNew.status === 0 && touchNew.json?.size === 0, 'touch creates');
writeFileSync(join(box, 'payload.txt'), 'payload-bytes');
const touchOld = vfs(['touch', 'box', 'payload.txt']);
assert(touchOld.status === 0, 'touch existing');
assert(readFileSync(join(box, 'payload.txt'), 'utf8') === 'payload-bytes', 'touch never truncates');

const rmRoot = vfs(['rm', '-r', 'box', '.']);
assert(rmRoot.status !== 0, 'cannot recursively delete via .');
const rmEmpty = vfs(['rm', 'box', '']);
assert(rmEmpty.status !== 0, 'cannot delete mount with empty path');

mkdirSync(join(box, 'tree', 'child'), { recursive: true });
writeFileSync(join(box, 'tree', 'child', 'x.txt'), 'x');
const wiped = vfs(['rm', '-r', 'box', 'tree']);
assert(wiped.status === 0, 'recursive remove of subtree');
assert(!existsSync(join(box, 'tree')), 'subtree is gone');
assert(existsSync(join(box, 'note.txt')), 'mount contents outside the subtree remain');

const moved = vfs(['mv', 'box', 'payload.txt', 'box', 'renamed.txt']);
assert(moved.status === 0 && moved.json?.path === 'renamed.txt', 'mv returns destination path');
const noReplace = vfs(['mv', 'box', 'renamed.txt', 'box', 'note.txt']);
assert(noReplace.status !== 0 && noReplace.json?.status === 409, 'mv refuses overwrite');

rmSync(root, { recursive: true, force: true });
finish(checks);
