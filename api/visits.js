// Vercel Serverless Function for counting unique website visitors.

const { setCors, isSameOrigin, rateLimit } = require('../lib/security');

const REPO_OWNER = process.env.GITHUB_OWNER || 'Narek-D8v';
const REPO_NAME = process.env.GITHUB_REPO || 'arduino-web-compiler';
const REPO_BRANCH = process.env.GITHUB_BRANCH || 'main';
// Stats live on a separate branch so they never conflict with code and build commits.
const STATS_BRANCH = process.env.STATS_BRANCH || 'site-stats';
const STATS_PATH = '.visitor-stats.json';
const MAX_DEVICES = 50000;

function githubHeaders() {
    const githubToken = process.env.MY_GITHUB_TOKEN;
    if (!githubToken) throw new Error('GitHub token not configured on server');
    return {
        'Authorization': `token ${githubToken}`,
        'Accept': 'application/vnd.github.v3+json',
        'Content-Type': 'application/json',
        'User-Agent': 'Arduino-Web-Compiler'
    };
}

const crypto = require('crypto');

const BOT_PATTERN = /bot|crawler|spider|slurp|curl|wget|python|httpclient|fetch|axios|node|scrapy|headless/i;

function isBot(ua) {
    return BOT_PATTERN.test(String(ua || ''));
}

function getVisitorKey(req) {
    const forwarded = String((req.headers && req.headers['x-forwarded-for']) || '').split(',')[0].trim();
    const realIp = String((req.headers && req.headers['x-real-ip']) || '').trim();
    const ip = forwarded || realIp;
    const ua = String((req.headers && req.headers['user-agent']) || '');
    if (isBot(ua)) return '';
    const raw = ip ? `${ip}|${ua}` : String((req.body && req.body.deviceId) || '').trim();
    if (!raw) return '';
    return crypto.createHash('sha256').update(raw).digest('hex').slice(0, 32);
}

async function ensureStatsBranch(headers) {
    const apiBase = `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}`;
    const branchUrl = `${apiBase}/git/ref/heads/${encodeURIComponent(STATS_BRANCH)}`;
    const existing = await fetch(branchUrl, { headers });
    if (existing.ok) return true;
    if (existing.status !== 404 && existing.status !== 409) return false;

    const baseRef = await fetch(`${apiBase}/git/ref/heads/${encodeURIComponent(REPO_BRANCH)}`, { headers });
    if (!baseRef.ok) return false;
    const base = await baseRef.json();
    const sha = base.object && base.object.sha;
    if (!sha) return false;

    const created = await fetch(`${apiBase}/git/refs`, {
        method: 'POST',
        headers,
        body: JSON.stringify({ ref: `refs/heads/${STATS_BRANCH}`, sha })
    });
    return created.ok || created.status === 422;
}

async function readStats() {
    const url = `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/contents/${STATS_PATH}?ref=${encodeURIComponent(STATS_BRANCH)}`;
    const response = await fetch(url, { headers: githubHeaders() });

    if (response.status === 404) {
        return { sha: null, data: { total: 0, devices: [] } };
    }

    if (!response.ok) {
        const details = await response.text();
        const error = new Error(`GitHub API error: ${response.status}`);
        error.status = response.status;
        error.details = details;
        throw error;
    }

    const json = await response.json();
    let parsed = {};
    try {
        parsed = JSON.parse(Buffer.from(json.content || '', 'base64').toString('utf8'));
    } catch (e) {
        parsed = {};
    }

    const devices = Array.isArray(parsed.devices)
        ? parsed.devices.filter(item => typeof item === 'string').slice(-MAX_DEVICES)
        : [];

    return {
        sha: json.sha,
        data: {
            total: Number.isFinite(parsed.total) ? Math.max(0, Math.round(parsed.total)) : devices.length,
            devices
        }
    };
}

async function writeStats(sha, data) {
    const url = `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/contents/${STATS_PATH}`;
    const content = Buffer.from(JSON.stringify(data, null, 2), 'utf8').toString('base64');
    const body = {
        message: 'Update visitor stats',
        content,
        branch: STATS_BRANCH
    };
    if (sha) body.sha = sha;

    let response = await fetch(url, {
        method: 'PUT',
        headers: githubHeaders(),
        body: JSON.stringify(body)
    });

    if (response.status === 422 && await ensureStatsBranch(githubHeaders())) {
        response = await fetch(url, {
            method: 'PUT',
            headers: githubHeaders(),
            body: JSON.stringify(body)
        });
    }

    if (!response.ok) {
        const details = await response.text();
        const error = new Error(`GitHub API error: ${response.status}`);
        error.status = response.status;
        error.details = details;
        throw error;
    }

    const json = await response.json();
    return json.content && json.content.sha ? json.content.sha : sha;
}

module.exports = async (req, res) => {
    setCors(req, res, 'GET,POST,OPTIONS');

    if (req.method === 'OPTIONS') {
        res.status(200).end();
        return;
    }

    if (!rateLimit(req, res, { name: 'visits', windowMs: 60 * 1000, max: 30 })) return;

    try {
        if (req.method === 'GET') {
            const { data } = await readStats();
            return res.status(200).json({
                success: true,
                total: data.total || data.devices.length,
                unique: data.devices.length
            });
        }

        if (req.method !== 'POST') {
            return res.status(405).json({
                success: false,
                error: 'Method not allowed. Use GET or POST.'
            });
        }

        if (!isSameOrigin(req)) {
            return res.status(403).json({ success: false, error: 'Request origin is not allowed' });
        }

        const deviceId = getVisitorKey(req);
        if (!deviceId) {
            const { data } = await readStats();
            return res.status(200).json({
                success: true,
                total: data.total || data.devices.length,
                unique: data.devices.length,
                newVisitor: false,
                bot: true
            });
        }

        let attempts = 0;
        while (attempts < 3) {
            attempts += 1;
            const { sha, data } = await readStats();
            const devices = data.devices.slice();
            let changed = false;

            if (!devices.includes(deviceId) && devices.length < MAX_DEVICES) {
                devices.push(deviceId);
                changed = true;
            }

            const total = Math.max(data.total || 0, devices.length);
            const nextData = { total, devices };

            if (!changed) {
                return res.status(200).json({
                    success: true,
                    total,
                    unique: devices.length,
                    newVisitor: false
                });
            }

            try {
                await writeStats(sha, nextData);
                return res.status(200).json({
                    success: true,
                    total,
                    unique: devices.length,
                    newVisitor: true
                });
            } catch (error) {
                if (attempts >= 3 || error.status !== 409) throw error;
            }
        }
    } catch (error) {
        console.error('Visits API Error:', error);
        return res.status(error.status || 500).json({
            success: false,
            error: error.status ? error.message : 'Internal server error',
            details: error.details,
            message: error.message
        });
    }
};
