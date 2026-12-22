'use strict';
// Adds newly archived files to the library DB while the server is running.
// DuckDB allows a single process to hold a database open, so whatever adds
// posts has to go through this one. Enabled by `server.ingest.roots`, which
// also attaches the DB read-write.
//
// An item is { id, path, isApng?, post? }. `post` is the metadata of a post the
// DB may not know yet; existing posts and paths are never overwritten.
//
// Writes run on their own connection, so their transaction can't capture the
// statements the server runs on its main one, and one batch at a time.

const fs = require('fs');
const path = require('path');

const q = (s) => `'${String(s).replace(/'/g, "''")}'`;
const text = (v) => (v == null ? 'NULL' : q(v));
const num = (v) => (v != null && v !== '' && Number.isFinite(Number(v)) ? String(Number(v)) : 'NULL');
const bool = (v) => (v ? 'TRUE' : 'FALSE');

// posts column -> SQL literal. Only columns the attached library has are written.
const POST_COLUMNS = {
    _id: (id) => String(id),
    rating: (_id, p) => text(p.rating),
    image_width: (_id, p) => num(p.width),
    image_height: (_id, p) => num(p.height),
    tags: (_id, p) => (p.tags.length ? `[${p.tags.map(q).join(',')}]` : '[]::VARCHAR[]'),
    fav_count: (_id, p) => num(p.favCount),
    md5: (_id, p) => text(p.md5),
    file_ext: (_id, p) => text(p.ext),
    parent_id: (_id, p) => num(p.parentId),
    change_seq: (_id, p) => num(p.changeSeq),
    duration: (_id, p) => num(p.duration),
    score: (_id, p) => num(p.score),
    ratio: (_id, p) => (Number(p.height) > 0 ? num(Number(p.width) / Number(p.height)) : 'NULL'),
    created_at: (_id, p) => text(p.createdAt),
    file_size: (_id, p) => num(p.fileSize),
    is_deleted: (_id, p) => bool(p.isDeleted),
};

const MAX_BATCH = 500;

class IngestError extends Error {}

function parseId(value) {
    const id = Number(value);
    if (!Number.isInteger(id) || id <= 0 || id > 2147483647) throw new IngestError(`bad post id: ${value}`);
    return id;
}

function createIngest({ connection, roots, db = 'file_db' }) {
    const allowed = roots.map((r) => path.resolve(r) + path.sep);
    let columns = null;
    let queue = Promise.resolve();

    const rows = async (sql) => (await connection.runAndReadAll(sql)).getRowObjects();
    const idSet = async (sql) => new Set((await rows(sql)).map((r) => Number(r._id)));

    async function loadColumns() {
        if (columns) return columns;
        const found = await rows(`SELECT table_name, column_name FROM duckdb_columns() WHERE database_name = ${q(db)};`);
        columns = new Map();
        for (const r of found) {
            if (!columns.has(r.table_name)) columns.set(r.table_name, new Set());
            columns.get(r.table_name).add(r.column_name);
        }
        return columns;
    }

    // Which of these ids the library already has a file or metadata for.
    async function check(ids) {
        const list = ids.map(parseId);
        if (!list.length) return { havePath: [], havePost: [] };
        const inList = list.join(',');
        return {
            havePath: [...await idSet(`SELECT _id FROM ${db}.posts_paths WHERE _id IN (${inList});`)],
            havePost: [...await idSet(`SELECT _id FROM ${db}.posts WHERE _id IN (${inList});`)],
        };
    }

    function validate(items) {
        if (!Array.isArray(items) || items.length > MAX_BATCH) throw new IngestError(`items must be an array of at most ${MAX_BATCH}`);
        const byId = new Map();
        for (const item of items) {
            const id = parseId(item && item.id);
            const file = typeof item.path === 'string' ? path.resolve(item.path) : '';
            if (!allowed.some((root) => file.startsWith(root))) throw new IngestError(`path outside the ingest roots for post ${id}`);
            if (!fs.existsSync(file)) throw new IngestError(`no file on disk for post ${id}`);
            if (item.post && !Array.isArray(item.post.tags)) throw new IngestError(`post ${id} has no tags array`);
            byId.set(id, { ...item, id, path: file });
        }
        return [...byId.values()];
    }

    async function write(items) {
        const cols = await loadColumns();
        const have = await check(items.map((i) => i.id));
        const havePost = new Set(have.havePost);
        const havePath = new Set(have.havePath);
        const posts = items.filter((i) => i.post && !havePost.has(i.id));
        const paths = items.filter((i) => !havePath.has(i.id));

        await connection.run('BEGIN TRANSACTION;');
        try {
            if (posts.length) {
                const names = Object.keys(POST_COLUMNS).filter((c) => cols.get('posts').has(c));
                const values = posts.map((i) => `(${names.map((c) => POST_COLUMNS[c](i.id, i.post)).join(',')})`);
                await connection.run(`INSERT INTO ${db}.posts (${names.join(',')}) VALUES ${values.join(',')};`);
                const tagRows = posts.flatMap((i) => [...new Set(i.post.tags)].map((t) => `(${q(t)},${i.id})`));
                if (cols.has('posts_tags') && tagRows.length) {
                    await connection.run(`INSERT INTO ${db}.posts_tags (tag, _id) VALUES ${tagRows.join(',')};`);
                }
            }
            if (paths.length) {
                const apng = cols.get('posts_paths').has('is_apng');
                const values = paths.map((i) => `(${i.id},${q(i.path)}${apng ? `,${bool(i.isApng)}` : ''})`);
                await connection.run(`INSERT INTO ${db}.posts_paths (_id, path${apng ? ', is_apng' : ''}) VALUES ${values.join(',')};`);
            }
            await connection.run('COMMIT;');
        } catch (err) {
            await connection.run('ROLLBACK;').catch(() => {});
            throw err;
        }
        return { newPostIds: posts.map((i) => i.id), posts: posts.length, paths: paths.length };
    }

    function add(items) {
        const run = queue.then(() => write(validate(items)));
        queue = run.catch(() => {});
        return run;
    }

    return { check, add };
}

module.exports = { createIngest, IngestError };
