// Bump this version after every deploy so users get the new files.
const CACHE_NAME = 'arduino-cloud-ide-v4';
const APP_SHELL = [
  '/',
  '/index.html',
  '/oled.html',
  '/site.webmanifest',
  '/favicon.ico',
  '/favicon-16x16.png',
  '/favicon-32x32.png',
  '/apple-touch-icon.png',
  '/android-chrome-192x192.png',
  '/android-chrome-512x512.png'
];

self.addEventListener('install', event => {
  event.waitUntil(
    caches.open(CACHE_NAME)
      .then(cache => cache.addAll(APP_SHELL))
      .then(() => self.skipWaiting())
  );
});

self.addEventListener('activate', event => {
  event.waitUntil(
    caches.keys()
      .then(keys => Promise.all(keys.filter(key => key !== CACHE_NAME).map(key => caches.delete(key))))
      .then(() => self.clients.claim())
  );
});

self.addEventListener('fetch', event => {
  const request = event.request;
  if (request.method !== 'GET') return;

  const url = new URL(request.url);
  if (url.pathname.startsWith('/api/') || url.hostname === 'raw.githubusercontent.com') return;

  if (request.mode === 'navigate') {
    event.respondWith((async () => {
      try {
        const response = await fetch(request);
        const copy = response.clone();
        const cache = await caches.open(CACHE_NAME);
        const path = url.pathname === '/oled.html' ? '/oled.html' : '/index.html';
        cache.put(path, copy);
        return response;
      } catch (e) {
        return (await caches.match(request)) || (await caches.match(url.pathname)) || (await caches.match('/index.html'));
      }
    })());
    return;
  }

  if (url.origin !== location.origin) return;

  event.respondWith(
    caches.match(request).then(cached => {
      const fresh = fetch(request).then(response => {
        if (response.ok) {
          const copy = response.clone();
          caches.open(CACHE_NAME).then(cache => cache.put(request, copy));
        }
        return response;
      }).catch(() => cached);
      return cached || fresh;
    })
  );
});
