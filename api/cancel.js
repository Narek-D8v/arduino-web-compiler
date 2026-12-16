// Vercel Serverless Function for cancelling a GitHub Actions run.

const { setCors, isSameOrigin, rateLimit } = require('../lib/security');

const REPO_OWNER = process.env.GITHUB_OWNER || 'Narek-D8v';
const REPO_NAME = process.env.GITHUB_REPO || 'arduino-web-compiler';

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

    if (!rateLimit(req, res, { name: 'cancel', windowMs: 10 * 60 * 1000, max: 20 })) return;

    try {
        const { run_id } = req.body || {};
        const runId = String(run_id ?? '').trim();
        if (!/^\d{1,20}$/.test(runId)) {
            return res.status(400).json({
                success: false,
                error: 'run_id is required'
            });
        }

        const githubToken = process.env.MY_GITHUB_TOKEN;
        if (!githubToken) {
            return res.status(500).json({
                success: false,
                error: 'GitHub token not configured on server'
            });
        }

        const response = await fetch(
            `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/actions/runs/${runId}/cancel`,
            {
                method: 'POST',
                headers: {
                    'Authorization': `token ${githubToken}`,
                    'Accept': 'application/vnd.github.v3+json',
                    'User-Agent': 'Arduino-Web-Compiler'
                }
            }
        );

        if (response.status === 202 || response.status === 204) {
            return res.status(200).json({
                success: true,
                message: 'Build cancelled successfully'
            });
        }

        const errorText = await response.text();
        return res.status(response.status).json({
            success: false,
            error: `GitHub API error: ${response.status}`,
            details: errorText
        });

    } catch (error) {
        console.error('Cancel API Error:', error);
        return res.status(500).json({
            success: false,
            error: 'Internal server error',
            message: error.message
        });
    }
};
