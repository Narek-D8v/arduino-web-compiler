const { setCors, isSameOrigin, rateLimit } = require('../lib/security');

const REPO_OWNER = process.env.GITHUB_OWNER || 'Narek-D8v';
const REPO_NAME = process.env.GITHUB_REPO || 'arduino-web-compiler';
const OLED_BRANCH = process.env.OLED_BRANCH || 'oled-builds';

const ALLOWED_BOARDS = new Set(['esp32', 'esp32-s3', 'esp32-c3']);
const ALLOWED_DISPLAYS = {
    'ssd1306-128x64': { w: 128, h: 64, kind: 0, label: 'SSD1306 128x64' },
    'ssd1306-128x32': { w: 128, h: 32, kind: 0, label: 'SSD1306 128x32' },
    'sh1106-128x64': { w: 128, h: 64, kind: 1, label: 'SH1106 128x64' }
};

function cleanText(value, limit) {
    return String(value ?? '').replace(/\0/g, '').slice(0, limit);
}

module.exports = async (req, res) => {
    setCors(req, res, 'POST,OPTIONS');

    if (req.method === 'OPTIONS') {
        res.status(200).end();
        return;
    }

    if (req.method !== 'POST') {
        return res.status(405).json({ success: false, error: 'Method not allowed. Use POST.' });
    }

    if (!isSameOrigin(req)) {
        return res.status(403).json({ success: false, error: 'Request origin is not allowed' });
    }

    if (!rateLimit(req, res, { name: 'oled-build', windowMs: 10 * 60 * 1000, max: 10 })) return;

    try {
        const body = req.body || {};
        const deviceId = cleanText(body.deviceId, 32).trim().toLowerCase();
        const board = String(body.board || 'esp32');
        const display = String(body.display || 'ssd1306-128x64');

        if (!/^[a-z0-9][a-z0-9-]{5,23}$/.test(deviceId)) {
            return res.status(400).json({
                success: false,
                error: 'Device ID must be 6-24 characters: lower case letters, digits and dashes'
            });
        }

        if (!ALLOWED_BOARDS.has(board)) {
            return res.status(400).json({ success: false, error: 'Unknown board' });
        }

        const displayInfo = ALLOWED_DISPLAYS[display];
        if (!displayInfo) {
            return res.status(400).json({ success: false, error: 'Unknown display' });
        }

        const githubToken = process.env.MY_GITHUB_TOKEN;
        if (!githubToken) {
            return res.status(500).json({ success: false, error: 'GitHub token not configured on server' });
        }

        const requestId = `oled-${Date.now()}-${Math.random().toString(36).slice(2, 8)}`;
        const fqbn = board === 'esp32-s3'
            ? 'esp32:esp32:esp32s3'
            : (board === 'esp32-c3' ? 'esp32:esp32:esp32c3' : 'esp32:esp32:esp32');

        const dispatch = await fetch(
            `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/dispatches`,
            {
                method: 'POST',
                headers: {
                    'Authorization': `token ${githubToken}`,
                    'Accept': 'application/vnd.github.v3+json',
                    'Content-Type': 'application/json',
                    'User-Agent': 'Arduino-Web-Compiler'
                },
                body: JSON.stringify({
                    event_type: 'oled_build',
                    client_payload: {
                        request_id: requestId,
                        board,
                        fqbn,
                        // Wi-Fi and broker passwords are never sent here. The board
                        // collects them on its own setup page.
                        secrets: {
                            DEVICE_ID: deviceId,
                            MQTT_HOST: cleanText(body.mqttHost, 96).trim() || 'broker.emqx.io',
                            MQTT_PORT: Math.min(65535, Math.max(1, Math.round(Number(body.mqttPort) || 8883))),
                            OLED_W: displayInfo.w,
                            OLED_H: displayInfo.h,
                            OLED_KIND: displayInfo.kind,
                            OLED_DISPLAY: display
                        }
                    }
                })
            }
        );

        if (dispatch.status !== 204) {
            const details = await dispatch.text();
            return res.status(dispatch.status).json({
                success: false,
                error: `GitHub API error: ${dispatch.status}`,
                details
            });
        }

        const repo = `${REPO_OWNER}/${REPO_NAME}`;
        // Firmware is published per device, so two devices never overwrite each other.
        const base = `https://raw.githubusercontent.com/${repo}/${OLED_BRANCH}/oled/${deviceId}`;
        return res.status(200).json({
            success: true,
            request_id: requestId,
            device_id: deviceId,
            board,
            display,
            display_label: displayInfo.label,
            manifest_url: `${base}/manifest.json`,
            meta_url: `${base}/meta.json`,
            firmware_url: `${base}/firmware.bin`
        });
    } catch (error) {
        console.error('OLED build error:', error);
        return res.status(500).json({ success: false, error: 'Internal server error', message: error.message });
    }
};
