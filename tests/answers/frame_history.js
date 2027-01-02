// The history of a frame: states and errors are of its window, and events of a place come as for the page
var out = [], f = document.body.appendChild(document.createElement('iframe')), W = f.contentWindow;
const of = (o) => o instanceof W.Object ? 'frame' : o instanceof Object ? 'page' : 'other', state = { a: [1] }, say = (n, v) => out.push(n + ' ' + v);
const error = (g) => { try { g(); return 'none'; } catch (e) { return e.name + ' ' + (e instanceof W.DOMException ? 'frame' : e instanceof DOMException ? 'page' : 'other'); } };
W.history.replaceState(state, ''); say('state', [of(W.history.state), of(W.history.state.a), W.history.state === W.history.state, W.history.state === state, JSON.stringify(W.history.state)]);
say('scrolling', W.history.scrollRestoration); W.history.scrollRestoration = 'manual'; say('scrolling', W.history.scrollRestoration + ' ' + history.scrollRestoration);
history.replaceState(new W.Object(), ''); say('state of the page', of(history.state));
say('function', error(() => W.history.pushState(() => 1, ''))); say('other site', error(() => W.history.pushState(1, '', 'http://x.test/'))); say('page', error(() => history.pushState(() => 1, '')));
const before = W.history.length; W.history.pushState(1, ''); say('length', W.history.length - before);
W.addEventListener('popstate', (e) => say('popstate', [e instanceof W.PopStateEvent, e.target === W, e.state, W.history.state, W.history.length - before]));
W.addEventListener('hashchange', (e) => say('hashchange', [e instanceof W.HashChangeEvent, e.target === W, e.newURL]));
W.location.hash = 'q'; say('at once', W.history.state); Promise.resolve().then(() => say('microtask', W.location.href)); setTimeout(() => out.push('end'), 100);
