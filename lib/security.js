// Shared security helpers for the Vercel API functions.
// - CORS is closed by default: no cross-origin access unless ALLOWED_ORIGIN is set.
// - Mutating endpoints accept requests only from the site's own origin.
// - A small in-memory rate limiter slows down abuse per IP address.

const buckets = new Map();

function headerValue(req, name) {
    const headers = (req && req.headers) || {};
    const value = headers[name];
    return String(Array.isArray(value) ? value.join(',') : (value || ''));
}

function firstValue(value) {
    return String(value || '').split(',')[0].trim();
}

function allowedOrigin() {
    return String(process.env.ALLOWED_ORIGIN || '').trim().replace(/\/+$/, '');
}

function requestHost(req) {
    const forwardedHost = firstValue(headerValue(req, 'x-forwarded-host'));
    return (forwardedHost || firstValue(headerValue(req, 'host'))).toLowerCase();
}

function setCors(req, res, methods) {
    res.setHeader('Vary', 'Origin');
    const allowed = allowedOrigin();
    const origin = headerValue(req, 'origin').trim();
    if (allowed && origin && origin === allowed) {
        res.setHeader('Access-Control-Allow-Origin', allowed);
        res.setHeader('Access-Control-Allow-Methods', methods);
        res.setHeader('Access-Control-Allow-Headers', 'Content-Type');
    }
}

function isSameOrigin(req) {
    const allowed = allowedOrigin();
    const origin = headerValue(req, 'origin').trim();
    const referer = headerValue(req, 'referer').trim();
    const source = origin || referer;
    if (!source) return false;
    try {
        const url = new URL(source);
        if (allowed && url.origin === allowed) return true;
        const host = requestHost(req);
        return Boolean(host) && url.host.toLowerCase() === host;
    } catch (error) {
        return false;
    }
}

function clientIp(req) {
    return firstValue(headerValue(req, 'x-forwarded-for')) ||
        firstValue(headerValue(req, 'x-real-ip')) ||
        'unknown';
}

function rateLimit(req, res, options) {
    const settings = options || {};
    const name = settings.name || 'api';
    const windowMs = settings.windowMs || 60 * 1000;
    const max = settings.max || 60;
    const key = `${name}:${clientIp(req)}`;
    const now = Date.now();

    let bucket = buckets.get(key);
    if (!bucket || now - bucket.start > windowMs) {
        bucket = { start: now, count: 0 };
        buckets.set(key, bucket);
    }
    bucket.count += 1;

    if (buckets.size > 5000) {
        for (const [itemKey, item] of buckets) {
            if (now - item.start > windowMs) buckets.delete(itemKey);
        }
    }

    if (bucket.count > max) {
        const retryAfter = Math.max(1, Math.ceil((bucket.start + windowMs - now) / 1000));
        res.setHeader('Retry-After', String(retryAfter));
        res.status(429).json({ success: false, error: 'Too many requests. Please try again later.' });
        return false;
    }
    return true;
}

module.exports = { setCors, isSameOrigin, clientIp, rateLimit };
