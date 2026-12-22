'use strict';
const test = require('node:test');
const assert = require('node:assert');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { DuckDBInstance } = require('@duckdb/node-api');
const { createIngest, IngestError } = require('../lib/ingest');

async function setup() {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'ingest-'));
    const instance = await DuckDBInstance.create(':memory:');
    const connection = await instance.connect();
    await connection.run(`ATTACH '${path.join(dir, 'lib.duckdb')}' AS file_db;`);
    await connection.run('CREATE TABLE file_db.posts (_id INTEGER PRIMARY KEY, rating VARCHAR, tags VARCHAR[], ratio DOUBLE, created_at TIMESTAMPTZ);');
    await connection.run('CREATE TABLE file_db.posts_paths (_id INTEGER PRIMARY KEY, path VARCHAR, is_apng BOOLEAN);');
    await connection.run('CREATE TABLE file_db.posts_tags (tag VARCHAR, _id INTEGER);');
    const file = path.join(dir, '7.jxl');
    fs.writeFileSync(file, 'x');
    const rows = async (sql) => (await connection.runAndReadAll(sql)).getRowObjectsJson();
    return { dir, file, rows, ingest: createIngest({ connection, roots: [dir] }) };
}

const post = { rating: 's', width: 200, height: 100, tags: ["it's", 'b', 'b'], createdAt: '2026-01-02T03:04:05-05:00' };

test('adds a post with its path and tag index, and is idempotent', async () => {
    const { file, rows, ingest } = await setup();
    assert.deepStrictEqual(await ingest.add([{ id: 7, path: file, post }]), { newPostIds: [7], posts: 1, paths: 1 });
    assert.deepStrictEqual(await ingest.add([{ id: 7, path: file, post }]), { newPostIds: [], posts: 0, paths: 0 });
    assert.strictEqual((await rows('SELECT ratio FROM file_db.posts'))[0].ratio, 2);
    assert.strictEqual((await rows("SELECT * FROM file_db.posts_tags WHERE tag = 'it''s'")).length, 1);
    assert.strictEqual((await rows('SELECT * FROM file_db.posts_tags')).length, 2);
    assert.deepStrictEqual(await ingest.check([7, 8]), { havePath: [7], havePost: [7] });
});

test('rejects files outside the roots, missing files and bad ids', async () => {
    const { dir, rows, ingest } = await setup();
    await assert.rejects(ingest.add([{ id: 7, path: path.join(dir, '..', 'x.jxl') }]), IngestError);
    await assert.rejects(ingest.add([{ id: 7, path: path.join(dir, 'gone.jxl') }]), IngestError);
    await assert.rejects(ingest.add([{ id: '1; DROP', path: dir }]), IngestError);
    assert.strictEqual((await rows('SELECT * FROM file_db.posts_paths')).length, 0);
});
