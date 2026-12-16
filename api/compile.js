const { setCors, isSameOrigin, rateLimit } = require('../lib/security');

const REPO_OWNER = process.env.GITHUB_OWNER || 'Narek-D8v';
const REPO_NAME = process.env.GITHUB_REPO || 'arduino-web-compiler';
const REPO_BRANCH = process.env.GITHUB_BRANCH || 'main';

const ALLOWED_BOARDS = new Set(['uno', 'nano', 'mega', 'esp32', 'esp32-s3', 'esp32-c3']);
const MAX_CODE_BYTES = 1000000;
const MAX_FILE_BYTES = 1000000;
const MAX_FILES = 40;
const MAX_PENDING_REQUESTS = 200;
const KEEP_PENDING_REQUESTS = 50;
const STALE_REQUEST_MS = 60 * 60 * 1000;

function cleanFileName(name) {
    return String(name || '')
        .replace(/\\/g, '/')
        .split('/')
        .pop()
        .replace(/[^a-zA-Z0-9._-]/g, '_')
        .replace(/^\.+/, '')
        .slice(0, 64);
}

function cleanText(value, limit, fallback = '') {
    const text = String(value ?? fallback).replace(/\0/g, '').slice(0, limit);
    return text || fallback;
}

function cleanColor(value) {
    return /^#[0-9a-f]{6}$/i.test(String(value || '')) ? String(value) : '#00e676';
}

function cleanBoard(value) {
    const board = String(value || 'uno').trim();
    return ALLOWED_BOARDS.has(board) ? board : 'uno';
}

function cleanFqbn(value) {
    return String(value || '')
        .replace(/[^a-zA-Z0-9:._=-]/g, '')
        .slice(0, 120);
}

function normalizeSmartWifi(raw, enabled) {
    if (!enabled || !raw || typeof raw !== 'object') return undefined;

    let apPass = cleanText(raw.apPass, 64, '');
    const apPassTooShort = Boolean(apPass && apPass.length < 8);
    if (apPassTooShort) apPass = '';

    const timeout = Number(raw.timeoutSeconds);
    const apSsid = cleanText(raw.apSsid, 48, 'ESP32-Setup').trim() || 'ESP32-Setup';
    const portalTitle = cleanText(raw.portalTitle, 64, 'ESP32 Wi-Fi Setup').trim() || 'ESP32 Wi-Fi Setup';
    return {
        enabled: true,
        apSsid,
        apPass,
        portalTitle,
        accent: cleanColor(raw.accent),
        timeoutSeconds: Number.isFinite(timeout) ? Math.min(60, Math.max(3, Math.round(timeout))) : 12,
        apPassTooShort
    };
}

async function githubJson(url, options) {
    const response = await fetch(url, options);
    if (response.ok) return response;
    const details = await response.text();
    const error = new Error(`GitHub API error: ${response.status}`);
    error.status = response.status;
    error.details = details;
    throw error;
}

function pendingTime(name) {
    const match = /^build-(\d+)-/.exec(name);
    return match ? Number(match[1]) : 0;
}

async function prunePendingRequests(headers) {
    const apiBase = `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}`;
    const refPath = `git/ref/heads/${encodeURIComponent(REPO_BRANCH)}`;

    for (let attempt = 0; attempt < 3; attempt += 1) {
        const refResponse = await githubJson(`${apiBase}/${refPath}`, { headers });
        const ref = await refResponse.json();
        const commitSha = ref.object && ref.object.sha;
        if (!commitSha) return false;

        const commitResponse = await githubJson(`${apiBase}/git/commits/${commitSha}`, { headers });
        const commit = await commitResponse.json();
        const treeSha = commit.tree && commit.tree.sha;
        if (!treeSha) return false;

        const treeResponse = await githubJson(`${apiBase}/git/trees/${treeSha}?recursive=1`, { headers });
        const tree = await treeResponse.json();
        const prefix = '.compile-requests/';
        const pending = (tree.tree || [])
            .filter(entry => entry.type === 'blob' && entry.path.startsWith(prefix) && /\.json$/i.test(entry.path))
            .map(entry => ({
                path: entry.path,
                name: entry.path.slice(prefix.length),
                time: pendingTime(entry.path.slice(prefix.length))
            }));

        if (pending.length <= KEEP_PENDING_REQUESTS) return false;

        pending.sort((a, b) => b.time - a.time || b.name.localeCompare(a.name));
        const now = Date.now();
        // Only remove old, stale requests above the keep limit. Fresh requests may still be queued.
        const toDelete = pending
            .slice(KEEP_PENDING_REQUESTS)
            .filter(item => item.time > 0 && now - item.time > STALE_REQUEST_MS);
        if (toDelete.length === 0) return false;

        const newTreeResponse = await githubJson(`${apiBase}/git/trees`, {
            method: 'POST',
            headers,
            body: JSON.stringify({
                base_tree: treeSha,
                tree: toDelete.map(item => ({
                    path: item.path,
                    mode: '100644',
                    type: 'blob',
                    sha: null
                }))
            })
        });
        const newTree = await newTreeResponse.json();

        const newCommitResponse = await githubJson(`${apiBase}/git/commits`, {
            method: 'POST',
            headers,
            body: JSON.stringify({
                message: `Cleanup compile requests (kept newest ${KEEP_PENDING_REQUESTS})`,
                tree: newTree.sha,
                parents: [commitSha]
            })
        });
        const newCommit = await newCommitResponse.json();

        const updateResponse = await fetch(`${apiBase}/git/refs/heads/${encodeURIComponent(REPO_BRANCH)}`, {
            method: 'PATCH',
            headers,
            body: JSON.stringify({ sha: newCommit.sha, force: false })
        });

        if (updateResponse.ok) return true;
        if (updateResponse.status !== 422) {
            const details = await updateResponse.text();
            const error = new Error(`GitHub API error: ${updateResponse.status}`);
            error.status = updateResponse.status;
            error.details = details;
            throw error;
        }
    }

    return false;
}

module.exports = async (req, res) => {
    setCors(req, res, 'POST,OPTIONS');

    if (req.method === 'OPTIONS') {
        res.status(200).end();
        return;
    }

    if (req.method !== 'POST') {
        return res.status(405).json({
            success: false,
            error: 'Method not allowed. Use POST.'
        });
    }

    if (!isSameOrigin(req)) {
        return res.status(403).json({ success: false, error: 'Request origin is not allowed' });
    }

    if (!rateLimit(req, res, { name: 'compile', windowMs: 10 * 60 * 1000, max: 10 })) return;

    try {
        const { code, files, secrets, board, fqbn, timestamp, features, smartWifi } = req.body || {};
        const cleanCode = String(code ?? '').replace(/\0/g, '');

        if (!cleanCode.trim()) {
            return res.status(400).json({
                success: false,
                error: 'Code is required in request body'
            });
        }

        if (cleanCode.length > MAX_CODE_BYTES) {
            return res.status(400).json({
                success: false,
                error: `Sketch exceeds the ${MAX_CODE_BYTES} character limit (${cleanCode.length} characters). Please reduce the sketch size.`
            });
        }

        const cleanFiles = [];
        if (Array.isArray(files)) {
            for (const file of files.slice(0, MAX_FILES)) {
                const name = cleanFileName(file && file.name);
                if (!name) continue;
                const content = String((file && file.content) ?? '').replace(/\0/g, '');
                if (content.length > MAX_FILE_BYTES) {
                    return res.status(400).json({
                        success: false,
                        error: `File "${name}" exceeds the ${MAX_FILE_BYTES} character limit (${content.length} characters). Please reduce or split the file.`
                    });
                }
                cleanFiles.push({ name, content });
            }
        }

        const cleanSecrets = secrets && typeof secrets === 'object' ? {
            WIFI_SSID: cleanText(secrets.WIFI_SSID, 512, ''),
            WIFI_PASS: cleanText(secrets.WIFI_PASS, 512, '')
        } : null;
        const dispatchSecrets = cleanSecrets && (cleanSecrets.WIFI_SSID || cleanSecrets.WIFI_PASS)
            ? cleanSecrets
            : undefined;

        const cleanBoardName = cleanBoard(board);
        const cleanFeatures = {
            smartWifi: Boolean((features && features.smartWifi) || (smartWifi && smartWifi.enabled)) && cleanBoardName.startsWith('esp32')
        };
        const cleanSmartWifi = normalizeSmartWifi(smartWifi, cleanFeatures.smartWifi);

        const githubToken = process.env.MY_GITHUB_TOKEN;
        if (!githubToken) {
            return res.status(500).json({
                success: false,
                error: 'GitHub token not configured on server'
            });
        }

        const requestId = `build-${Date.now()}-${Math.random().toString(36).slice(2, 8)}`;
        const requestPath = `.compile-requests/${requestId}.json`;
        const requestBody = JSON.stringify({
            code: cleanCode,
            files: cleanFiles,
            features: cleanFeatures,
            smartWifi: cleanSmartWifi
        });

        const headers = {
            'Authorization': `token ${githubToken}`,
            'Accept': 'application/vnd.github.v3+json',
            'Content-Type': 'application/json',
            'User-Agent': 'Arduino-Web-Compiler'
        };

        const pendingResponse = await fetch(
            `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/contents/.compile-requests?ref=${encodeURIComponent(REPO_BRANCH)}`,
            { headers }
        );
        if (pendingResponse.status === 200) {
            const pending = await pendingResponse.json();
            if (Array.isArray(pending) && pending.length >= MAX_PENDING_REQUESTS) {
                let pruned = false;
                try {
                    pruned = await prunePendingRequests(headers);
                } catch (cleanupError) {
                    console.error('Pending requests cleanup failed:', cleanupError);
                }
                if (!pruned) {
                    return res.status(429).json({
                        success: false,
                        error: 'Too many pending builds. Please try again in a few minutes.'
                    });
                }
            }
        }

        await githubJson(
            `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/contents/${requestPath}`,
            {
                method: 'PUT',
                headers,
                body: JSON.stringify({
                    message: `Compile request: ${timestamp || new Date().toISOString()}`,
                    content: Buffer.from(requestBody, 'utf8').toString('base64'),
                    branch: REPO_BRANCH
                })
            }
        );

        const dispatchResponse = await fetch(
            `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/dispatches`,
            {
                method: 'POST',
                headers,
                body: JSON.stringify({
                    event_type: 'compile_cmd',
                    client_payload: {
                        request_id: requestId,
                        project_path: requestPath,
                        board: cleanBoardName,
                        fqbn: cleanFqbn(fqbn),
                        timestamp: timestamp || new Date().toISOString(),
                        source: 'web-interface',
                        features: cleanFeatures,
                        secrets: dispatchSecrets
                    }
                })
            }
        );

        const warnings = [];
        if (cleanSmartWifi && cleanSmartWifi.apPassTooShort) {
            warnings.push('Smart Wi-Fi AP password must be at least 8 characters; an open access point will be used.');
        }

        if (dispatchResponse.status === 204) {
            return res.status(200).json({
                success: true,
                message: 'Compilation triggered successfully',
                repository: `${REPO_OWNER}/${REPO_NAME}`,
                request_id: requestId,
                timestamp: new Date().toISOString(),
                warnings
            });
        }

        const errorText = await dispatchResponse.text();
        return res.status(dispatchResponse.status).json({
            success: false,
            error: `GitHub API error: ${dispatchResponse.status}`,
            details: errorText
        });

    } catch (error) {
        console.error('Compilation API Error:', error);
        return res.status(error.status || 500).json({
            success: false,
            error: error.status ? error.message : 'Internal server error',
            details: error.details,
            message: error.message
        });
    }
};
