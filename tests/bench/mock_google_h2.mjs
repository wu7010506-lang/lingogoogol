// Offline stand-in for the Google endpoints used by a transfer, with realistic
// service times. The earlier in-process mocks answer instantly, which hides the
// only thing that limits a real upload: how many requests are in flight.
//
// Calibration (live measurements, 2026-10-18 .. 2026-12-16):
//   * A batch runs its parts one after another, about 0.5 s per create plus
//     roughly 1 s of fixed overhead (8 parts 5-5.7 s, 16 parts ~10 s, 100 parts
//     40-55 s).
//   * One service account levels off at 25-39 creates/s however many requests
//     are outstanding.
//   * The measured uplink is 11.48 MB/s (100 Mbps Ethernet).
//   * 1-2 % of large batches fail as a whole with HTTP 500 internalError.
//
//   node mock_google_h2.mjs --port 8443 --key k.pem --cert c.pem [options]
import http2 from 'node:http2';
import fs from 'node:fs';
import zlib from 'node:zlib';
import crypto from 'node:crypto';
import { promisify } from 'node:util';

const gunzip = promisify(zlib.gunzip);
const gzip = promisify(zlib.gzip);

const opt = {
    port: 8443, key: '', cert: '', seed: 1,
    uplink: 11.48e6,            // bytes/s shared by every request body
    downlink: 11.48e6,          // bytes/s shared by every response body
    createMs: 500, patchMs: 500, getMs: 200, idsMs: 300,
    overheadMs: 1000, singleMs: 900, singleGetMs: 100, jitter: 0.35,
    accountSlots: 16,           // concurrent operations served per account
    streams: 100,               // SETTINGS_MAX_CONCURRENT_STREAMS
    batchFail: 0.0,             // chance that a whole batch returns 500
    partFail: 0.0,              // chance that one part returns 503
    resetRate: 0.0,             // chance that a connection is dropped per request
    userUnits: 325000, projectUnits: 1000000,   // documented units per minute
    store: 'hash',              // 'full' keeps content for downloads
    batchPlain: false,          // never compress the answer to a batch
    missRate: 0.0,              // chance that a blob is not found, at any time
    quiet: false, statsFile: '',
};
for (let i = 2; i < process.argv.length; ++i) {
    const name = process.argv[i].replace(/^--/, '');
    if (!(name in opt)) { console.error(`unknown option --${name}`); process.exit(2); }
    if (typeof opt[name] === 'boolean') { opt[name] = true; continue; }
    const value = process.argv[++i];
    opt[name] = typeof opt[name] === 'number' ? Number(value) : value;
}

let state = opt.seed >>> 0;
const random = () => {          // mulberry32: repeatable runs for comparisons
    state = (state + 0x6D2B79F5) >>> 0;
    let t = state;
    t = Math.imul(t ^ (t >>> 15), t | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
};
const jittered = ms => {
    const normal = Math.sqrt(-2 * Math.log(1 - random())) * Math.cos(2 * Math.PI * random());
    return ms * Math.exp(opt.jitter * normal - opt.jitter * opt.jitter / 2);
};
const sleep = ms => new Promise(done => setTimeout(done, ms));

// Virtual-time link: accumulates debt and sleeps only when it exceeds the timer
// resolution, so the average rate is exact without one timer per frame.
class Link {
    constructor(rate) { this.rate = rate; this.free = 0; this.bytes = 0; }
    async take(size) {
        const now = performance.now();
        this.free = Math.max(this.free, now - 5) + size / this.rate * 1000;
        this.bytes += size;
        const wait = this.free - now;
        if (wait > 15) await sleep(wait);
    }
}
const uplink = new Link(opt.uplink), downlink = new Link(opt.downlink);

class Slots {
    constructor(count) { this.free = count; this.waiting = []; }
    acquire() {
        if (this.free > 0) { --this.free; return Promise.resolve(); }
        return new Promise(done => this.waiting.push(done));
    }
    release() { const next = this.waiting.shift(); if (next) next(); else ++this.free; }
}

class Quota {                    // sliding one-minute window in one-second buckets
    constructor(limit) { this.limit = limit; this.buckets = new Map(); this.total = 0; }
    charge(units) {
        const second = Math.floor(performance.now() / 1000);
        for (const [at, used] of this.buckets) {
            if (at > second - 60) break;
            this.total -= used; this.buckets.delete(at);
        }
        // Rejected calls still count toward the quota, as documented.
        this.buckets.set(second, (this.buckets.get(second) ?? 0) + units);
        this.total += units;
        return this.total <= this.limit;
    }
}

const accounts = new Map(), projects = new Map(), blobs = new Map();
const stats = {
    requests: 0, batches: 0, singles: 0, parts: 0, creates: 0, duplicates: 0, gets: 0, patches: 0,
    deletes: 0, ids: 0, tokens: 0, rateLimited: 0, failedBatches: 0, failedParts: 0, resets: 0, notFound: 0,
    rejected: 0, sessions: 0, streamsNow: 0, streamsPeak: 0, lanesNow: 0, lanesPeak: 0,
    contentBytes: 0, perAccountPeak: 0, aborted: 0,
};
let nextId = 1, firstCreate = 0, lastCreate = 0;
// Like the real ones, IDs never repeat, not even after a restart of this server.
const series = Date.now().toString(36).padStart(9, '0');

const accountOf = headers => {
    const token = /^Bearer tok\.(.+)$/.exec(headers.authorization ?? '')?.[1];
    if (!token) return null;
    const email = Buffer.from(token, 'base64url').toString();
    let account = accounts.get(email);
    if (!account) {
        const project = email.slice(email.indexOf('@') + 1);
        if (!projects.has(project)) projects.set(project, new Quota(opt.projectUnits));
        account = { email, slots: new Slots(opt.accountSlots), quota: new Quota(opt.userUnits),
                    project: projects.get(project), lanes: 0, creates: 0 };
        accounts.set(email, account);
    }
    return account;
};

const errorBody = (code, reason) => JSON.stringify({
    error: { code, message: reason, errors: [{ domain: 'global', reason, message: reason }] } });

const apply = (account, method, target, body) => {
    const url = new URL(target, 'https://mock');
    if (method === 'GET' && url.pathname === '/drive/v3/files/generateIds') {
        const count = Number(url.searchParams.get('count') ?? 10);
        ++stats.ids;
        const ids = Array.from({ length: count }, () => `mock${series}${String(nextId++).padStart(20, '0')}`);
        return [200, JSON.stringify({ space: url.searchParams.get('space') ?? 'drive', ids })];
    }
    const id = /^\/drive\/v3\/files\/([^/]+)$/.exec(url.pathname)?.[1];
    if (method === 'POST' && url.pathname === '/drive/v3/files') {
        let doc;
        try { doc = JSON.parse(body); } catch { return [400, errorBody(400, 'badRequest')]; }
        if ([...(doc.description ?? '')].length > 25000) return [400, errorBody(400, 'invalid')];
        const key = doc.id ?? `legacy${nextId++}`;
        if (blobs.has(key)) { ++stats.duplicates; return [409, errorBody(409, 'fileIdInUse')]; }
        const description = doc.description ?? '';
        const entry = { name: doc.name ?? '', owner: account.email, length: description.length,
                        appProperties: doc.appProperties };
        if (opt.store === 'full' || description.startsWith('[') || description.length < 64)
            entry.description = description;
        else entry.hash = crypto.createHash('sha256').update(description).digest('hex');
        blobs.set(key, entry);
        ++stats.creates; ++account.creates;
        stats.contentBytes += description.length;
        lastCreate = performance.now();
        firstCreate ||= lastCreate;
        return [200, JSON.stringify({ kind: 'drive#file', id: key, name: entry.name })];
    }
    if (!id || (!blobs.has(id) && method !== 'PATCH')) { ++stats.notFound; return [404, errorBody(404, 'notFound')]; }
    if (method === 'GET') {
        ++stats.gets;
        const entry = blobs.get(id);
        // Nothing is shared: each account only sees what it created.
        if ((entry.owner && entry.owner !== account.email) || (opt.missRate && random() < opt.missRate)) {
            ++stats.notFound;
            return [404, errorBody(404, 'notFound')];
        }
        return [200, JSON.stringify({ id, name: entry.name, description: entry.description ?? '',
                                      spaces: ['drive'], trashed: false, appProperties: entry.appProperties })];
    }
    if (method === 'PATCH') {
        ++stats.patches;
        const entry = blobs.get(id) ?? { owner: account.email };
        Object.assign(entry, JSON.parse(body));
        blobs.set(id, entry);
        return [200, JSON.stringify({ id, name: entry.name })];
    }
    if (method === 'DELETE') { ++stats.deletes; blobs.delete(id); return [204, '']; }
    return [404, errorBody(404, 'notFound')];
};

const cost = (method, target) =>
    method === 'GET' ? (target.includes('generateIds') ? 50 : 5) : 50;
const serviceMs = (method, target) =>
    method === 'GET' ? (target.includes('generateIds') ? opt.idsMs : opt.getMs)
                     : method === 'PATCH' ? opt.patchMs : opt.createMs;

const operate = async (account, method, target, body) => {
    ++stats.parts;
    const units = cost(method, target);
    // Both scopes are charged even when the first one already rejects the call.
    const userOk = account.quota.charge(units), projectOk = account.project.charge(units);
    if (!userOk || !projectOk) {
        ++stats.rateLimited;
        await sleep(30);
        return [403, errorBody(403, userOk ? 'rateLimitExceeded' : 'userRateLimitExceeded')];
    }
    await account.slots.acquire();
    try {
        await sleep(jittered(serviceMs(method, target)));
        if (opt.partFail && random() < opt.partFail) { ++stats.failedParts; return [503, errorBody(503, 'backendError')]; }
        return apply(account, method, target, body);
    } finally { account.slots.release(); }
};

const parseBatch = (body, boundary) => {
    const marker = `--${boundary}`, parts = [];
    for (const block of body.split(marker).slice(1)) {
        if (block.startsWith('--')) break;
        const contentId = /content-id:\s*(\S+)/i.exec(block)?.[1] ?? '';
        const start = block.indexOf('\r\n\r\n');
        if (start < 0) continue;
        const http = block.slice(start + 4);
        const split = http.indexOf('\r\n\r\n');
        const head = split < 0 ? http : http.slice(0, split);
        const [, method, target] = /^(\S+) (\S+)/.exec(head) ?? [];
        if (!method) continue;
        // The payload ends before the CRLF that precedes the next boundary.
        parts.push({ contentId, method, target, body: split < 0 ? '' : http.slice(split + 4).replace(/\r\n$/, '') });
    }
    return parts;
};

const readBody = async stream => {
    const chunks = [];
    for await (const chunk of stream) { await uplink.take(chunk.length); chunks.push(chunk); }
    return Buffer.concat(chunks);
};

const respond = async (stream, status, headers, text, request) => {
    if (stream.destroyed) { ++stats.aborted; return; }
    let body = Buffer.from(text);
    if (/gzip/.test(request['accept-encoding'] ?? '') && body.length > 512) {
        body = await gzip(body, { level: 1 });
        headers['content-encoding'] = 'gzip';
    }
    stream.respond({ ':status': status, ...headers, 'content-length': body.length });
    for (let at = 0; at < body.length; at += 65536) {
        const piece = body.subarray(at, at + 65536);
        await downlink.take(piece.length);
        if (stream.destroyed) { ++stats.aborted; return; }
        stream.write(piece);
    }
    stream.end();
};

const handle = async (stream, headers) => {
    const method = headers[':method'], path = headers[':path'];
    ++stats.requests;
    if (path === '/__stats') {
        for await (const _ of stream);
        const seconds = (lastCreate - firstCreate) / 1000;
        return respond(stream, 200, { 'content-type': 'application/json' }, JSON.stringify({
            ...stats, seconds, createsPerSecond: seconds > 0 ? stats.creates / seconds : 0,
            uplinkBytes: uplink.bytes, downlinkBytes: downlink.bytes, accounts: accounts.size,
            accountCreates: [...accounts.values()].map(a => a.creates) }), {});
    }
    if (path === '/__quit') { for await (const _ of stream); stream.respond({ ':status': 200 }); stream.end(); setTimeout(() => process.exit(0), 50); return; }
    if (path === '/__seed') {
        for (const [id, entry] of Object.entries(JSON.parse((await readBody(stream)).toString()))) blobs.set(id, { owner: '', ...entry });
        stream.respond({ ':status': 200 }); stream.end(); return;
    }
    if (path === '/token') {
        const form = new URLSearchParams((await readBody(stream)).toString());
        const email = JSON.parse(Buffer.from(form.get('assertion').split('.')[1], 'base64url')).iss;
        ++stats.tokens;
        await sleep(jittered(250));
        return respond(stream, 200, { 'content-type': 'application/json' }, JSON.stringify({
            access_token: `tok.${Buffer.from(email).toString('base64url')}`, expires_in: 3600, token_type: 'Bearer' }), headers);
    }
    const account = accountOf(headers);
    if (opt.resetRate && random() < opt.resetRate) {
        ++stats.resets; stream.session?.destroy(); return;
    }
    const raw = await readBody(stream);
    if (!account) return respond(stream, 401, { 'content-type': 'application/json' }, errorBody(401, 'authError'), headers);
    ++account.lanes; ++stats.lanesNow;
    stats.lanesPeak = Math.max(stats.lanesPeak, stats.lanesNow);
    stats.perAccountPeak = Math.max(stats.perAccountPeak, account.lanes);
    try {
        const text = (headers['content-encoding'] === 'gzip' ? await gunzip(raw) : raw).toString();
        if (method === 'POST' && path.startsWith('/batch/')) {
            ++stats.batches;
            const boundary = /boundary="?([^";]+)"?/.exec(headers['content-type'] ?? '')?.[1];
            const parts = parseBatch(text, boundary);
            if (!parts.length) { ++stats.rejected; return respond(stream, 400, {}, errorBody(400, 'badRequest'), headers); }
            const broken = opt.batchFail > 0 && random() < opt.batchFail;
            if (broken) ++stats.failedBatches;
            await sleep(jittered(opt.overheadMs));
            let out = '';
            for (const part of parts) {
                const [status, body] = broken
                    ? (await sleep(jittered(serviceMs(part.method, part.target))), [500, errorBody(500, 'internalError')])
                    : await operate(account, part.method, part.target, part.body);
                out += `--batch_mock\r\nContent-Type: application/http\r\nContent-ID: response-${part.contentId}\r\n\r\n` +
                       `HTTP/1.1 ${status} ${status < 300 ? 'OK' : 'Error'}\r\nContent-Type: application/json; charset=UTF-8\r\n` +
                       `Content-Length: ${Buffer.byteLength(body)}\r\n\r\n${body}\r\n`;
            }
            return respond(stream, 200, { 'content-type': 'multipart/mixed; boundary=batch_mock' }, `${out}--batch_mock--\r\n`,
                opt.batchPlain ? {} : headers);
        }
        ++stats.singles;
        await sleep(jittered(method === 'GET' ? opt.singleGetMs : opt.singleMs));
        const [status, body] = await operate(account, method, path, text);
        return respond(stream, status, { 'content-type': 'application/json' }, body, headers);
    } finally { --account.lanes; --stats.lanesNow; }
};

const server = http2.createSecureServer({
    key: fs.readFileSync(opt.key), cert: fs.readFileSync(opt.cert), allowHTTP1: false,
    maxSessionMemory: 512,
    settings: { maxConcurrentStreams: opt.streams, initialWindowSize: 262144 },
});
server.on('session', session => {
    ++stats.sessions;
    session.setLocalWindowSize?.(16 * 1024 * 1024);
    session.on('error', () => {});
});
server.on('stream', (stream, headers) => {
    ++stats.streamsNow;
    stats.streamsPeak = Math.max(stats.streamsPeak, stats.streamsNow);
    stream.on('close', () => --stats.streamsNow);
    stream.on('error', () => {});
    handle(stream, headers).catch(error => {
        if (!stream.destroyed && error?.code !== 'ERR_STREAM_PREMATURE_CLOSE' && error?.code !== 'ABORT_ERR') console.error('mock:', error?.message ?? error);
        ++stats.aborted;
        stream.destroy();
    });
});
server.on('sessionError', () => {});
server.listen(opt.port, '127.0.0.1', () => console.log(`mock ready on https://127.0.0.1:${opt.port}`));

if (!opt.quiet) {
    let previous = { creates: 0, up: 0 };
    setInterval(() => {
        const line = `lanes=${stats.lanesNow} streams=${stats.streamsNow} creates/s=${stats.creates - previous.creates}` +
            ` up=${((uplink.bytes - previous.up) / 1e6).toFixed(2)}MB/s total=${stats.creates} 403=${stats.rateLimited} dup=${stats.duplicates}`;
        if (stats.streamsNow || stats.creates !== previous.creates) console.log(line);
        previous = { creates: stats.creates, up: uplink.bytes };
    }, 1000).unref();
}
