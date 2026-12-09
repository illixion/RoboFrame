// Service worker for the RoboFrame PWA.
//
// Caches the static app shell (HTML, CSS, JS modules, manifest, icons) using a
// network-first strategy so online kiosks always pick up updates immediately
// while installed PWAs still boot cleanly during transient server restarts.
// Dynamic API routes (/get, /rpc, /search, /history, /custom_page, etc.) are
// never cached.

const CACHE_NAME = 'roboframe-shell-v1';

const SHELL_ASSETS = [
    './',
    './index.html',
    './manifest.webmanifest',
    './styles/app.css',
    './styles/settings.css',
    './auth-overlay.css',
    './auth-overlay.js',
    './sobel.js',
    './icons/icon.svg',
    './icons/icon-192.png',
    './icons/icon-512.png',
    './modules/main.js',
    './modules/config.js',
    './modules/state.js',
    './modules/ui.js',
    './modules/settings.js',
    './modules/slideshow.js',
    './modules/ws-client.js',
    './modules/visibility.js',
    './modules/tags.js',
    './modules/weather.js',
    './modules/sensors.js',
    './modules/effects.js',
    './modules/nightlight.js',
    './modules/sobel-focus.js',
    './modules/toast.js',
];

const API_PREFIXES = [
    '/get',
    '/save',
    '/history',
    '/addtohistory',
    '/post',
    '/search',
    '/random',
    '/count',
    '/browse',
    '/custom_page',
    '/rpc',
    '/debug',
];

self.addEventListener('install', (event) => {
    event.waitUntil(
        caches.open(CACHE_NAME)
            .then((cache) => cache.addAll(SHELL_ASSETS))
            .catch(() => { /* partial shell cache is fine; network-first fills in */ })
            .then(() => self.skipWaiting()),
    );
});

self.addEventListener('activate', (event) => {
    event.waitUntil(
        caches.keys()
            .then((keys) => Promise.all(
                keys.filter((k) => k !== CACHE_NAME).map((k) => caches.delete(k)),
            ))
            .then(() => self.clients.claim()),
    );
});

function isApiRequest(url) {
    const scopePath = new URL(self.registration.scope).pathname.replace(/\/$/, '');
    const rel = url.pathname.startsWith(scopePath)
        ? url.pathname.slice(scopePath.length)
        : url.pathname;
    return API_PREFIXES.some((prefix) => rel === prefix || rel.startsWith(`${prefix}/`) || rel.startsWith(`${prefix}.`));
}

self.addEventListener('fetch', (event) => {
    const { request } = event;
    if (request.method !== 'GET') return;

    const url = new URL(request.url);
    if (url.origin !== self.location.origin) return;
    if (isApiRequest(url)) return;

    // Network-first for shell assets: fresh when online, cached fallback when offline.
    event.respondWith(
        fetch(request)
            .then((response) => {
                if (response && response.ok && response.type === 'basic') {
                    const copy = response.clone();
                    caches.open(CACHE_NAME).then((cache) => cache.put(request, copy));
                }
                return response;
            })
            .catch(() => caches.match(request, { ignoreSearch: request.mode === 'navigate' })),
    );
});
