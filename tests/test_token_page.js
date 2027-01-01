// Execute the shipped page script with an isolated DOM and recorded transport.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(process.argv[2], 'utf8');

function page(timeoutSignal) {
    const elements = new Map();
    const handlers = {};
    const requests = [], blobs = [], revoked = [], responses = [];
    const element = (selector) => {
        if (!elements.has(selector)) {
            elements.set(selector, {
                hidden: ['#download', '#account', '#phone-session', '#verification'].includes(selector),
                value: '', href: '', textContent: '', disabled: false, listeners: {},
                addEventListener(event, callback) { this.listeners[event] = callback; },
                removeAttribute(name) { this[name] = ''; },
                focus() {},
                set innerHTML(_) { throw new Error('Personal fields must use textContent'); },
            });
        }
        return elements.get(selector);
    };
    class PageURL extends URL {}
    PageURL.createObjectURL = (blob) => { blobs.push(blob); return `blob:mock-${blobs.length}`; };
    PageURL.revokeObjectURL = (url) => revoked.push(url);
    const context = vm.createContext({
        document: {querySelector: element},
        window: {addEventListener(event, callback) { handlers[event] = callback; }},
        URL: PageURL, URLSearchParams, AbortController,
        AbortSignal: timeoutSignal ? {timeout() { return timeoutSignal; }, any: AbortSignal.any.bind(AbortSignal)} : AbortSignal, Blob,
        setTimeout() { return 1; }, clearTimeout() {},
        async fetch(url, options) {
            requests.push({url: new URL(url), options});
            const next = responses.shift();
            assert.notEqual(next, undefined, 'Unexpected transport request');
            if (next instanceof Error) throw next;
            if (typeof next === 'function') return next(url, options);
            return {status: 200, async json() { return next; }};
        },
    });
    vm.runInContext(source, context);
    return {context, element, requests, blobs, revoked, responses, handlers,
        offer(result, signal) {
            context.result = result; context.signal = signal;
            return vm.runInContext('offerToken(result, signal)', context);
        },
        async submit() {
            element('#email').value = ' nickname '; element('#password').value = 'mock-password';
            await element('#sign-in').listeners.submit({preventDefault() {}});
        },
    };
}
const session = () => ({code: 0, profile: {id: 42}, profileToken: {id: 'token-record-777', token: 'mock-token+/'}});
const owned = () => ({code: 0, is_my_profile: true, profile: {id: 42, login: '<img src=x onerror=fail()>'}});
const hidden = (p) => {
    assert.equal(p.element('#download').hidden, true);
    assert.equal(p.element('#download').href, '');
    assert.equal(p.element('#account').hidden, true);
    assert.equal(p.element('#account').textContent, '');
    assert.equal(p.blobs.length, 0);
};

(async () => {
    {
        const p = page(); p.responses.push(owned());
        await p.offer(session());
        assert.equal(p.requests.length, 1);
        const {url, options} = p.requests[0];
        assert.equal(url.origin, 'https://api-s.anixsekai.com');
        assert.equal(url.pathname, '/profile/42');
        assert.equal(url.searchParams.get('token'), 'mock-token+/');
        assert.equal(options.method, 'GET');
        assert.equal(options.credentials, 'omit');
        assert.equal(options.cache, 'no-store');
        assert.equal(options.redirect, 'error');
        assert.equal(p.element('#download').hidden, false);
        assert.equal(p.element('#account').hidden, false);
        assert.equal(p.element('#account').textContent, '<img src=x onerror=fail()> · ID Anixart 42');
        assert.equal(await p.blobs[0].text(), 'mock-token+/' + String.fromCharCode(10));
        p.handlers.pagehide();
        assert.equal(p.element('#download').hidden, true);
        assert.deepEqual(p.revoked, ['blob:mock-1']);
        assert.equal(p.element('#account').textContent, '');
    }
    for (const id of [undefined, null, '42', 0, -1, 1.5, 2147483648, Infinity, NaN]) {
        const p = page(), result = session(); result.profile.id = id;
        await assert.rejects(p.offer(result)); hidden(p); assert.equal(p.requests.length, 0);
    }
    for (const token of [undefined, null, '', 'a'.repeat(257), 'two words', 'line' + String.fromCharCode(10) + 'break', 'bad' + String.fromCharCode(127), 'токен']) {
        const p = page(), result = session(); result.profileToken.token = token;
        await assert.rejects(p.offer(result)); hidden(p); assert.equal(p.requests.length, 0);
    }
    for (const flag of [undefined, false, 'true', 1, null]) {
        const p = page(), response = owned(); response.is_my_profile = flag; p.responses.push(response);
        await assert.rejects(p.offer(session())); hidden(p);
    }
    for (const id of [43, '42', undefined, 42.5]) {
        const p = page(), response = owned(); response.profile.id = id; p.responses.push(response);
        await assert.rejects(p.offer(session())); hidden(p);
    }
    for (const response of [{code: 3}, {code: 0}, null, {}, new Error('network'),
        async () => ({status: 403}), async () => ({status: 500}),
        async () => ({status: 200, async json() { throw new Error('json'); }})]) {
        const p = page(); p.responses.push(response);
        await assert.rejects(p.offer(session())); hidden(p);
    }
    {
        const p = page(), controller = new AbortController(); controller.abort();
        await assert.rejects(p.offer(session(), controller.signal)); hidden(p); assert.equal(p.requests.length, 0);
    }
    {
        const p = page(), controller = new AbortController();
        p.responses.push(async () => { controller.abort(); return {status: 200, async json() {return owned();}}; });
        await assert.rejects(p.offer(session(), controller.signal)); hidden(p);
    }
    {
        const p = page(); p.responses.push(session(), owned()); await p.submit();
        assert.equal(p.requests.length, 2);
        assert.equal(p.requests[0].url.pathname, '/auth/signIn');
        assert.equal(p.requests[0].options.body.get('login'), 'nickname');
        assert.equal(p.element('#password').value, '');
        assert.equal(p.element('#download').hidden, false);
    }
    {
        const p = page(); let complete;
        p.responses.push(session(), () => new Promise(resolve => { complete = resolve; }));
        const pending = p.submit();
        // Let the real submit callback reach the pending profile verification.
        while (!complete) await new Promise(resolve => setImmediate(resolve));
        p.handlers.pagehide();
        complete({status: 200, async json() { return owned(); }});
        await pending; hidden(p);
        assert.equal(p.requests[1].options.signal.aborted, true);
    }
    {
        const p = page(); p.responses.push({code: 3}); await p.submit(); hidden(p);
        assert.equal(p.requests.length, 1);
        assert.match(p.element('#status').textContent, /пароль/);
    }
    {
        const timeout = new AbortController(), p = page(timeout.signal);
        p.responses.push(async () => {
            timeout.abort(new DOMException('Timeout', 'TimeoutError'));
            throw new Error('fetch aborted');
        });
        await p.submit(); hidden(p);
        assert.match(p.element('#status').textContent, /Время ожидания/);
        assert.equal(p.element('#submit').disabled, false);
    }
    {
        const timeout = new AbortController(), p = page(timeout.signal);
        p.responses.push(session(), async () => {
            timeout.abort(new DOMException('Timeout', 'TimeoutError'));
            return {status: 200, async json() {return owned();}};
        });
        await p.submit(); hidden(p);
        assert.match(p.element('#status').textContent, /Время ожидания/);
    }
    {
        const p = page(); p.responses.push(owned()); await p.offer(session());
        const invalid = session(); invalid.profile.id = 0;
        await assert.rejects(p.offer(invalid));
        assert.equal(p.element('#download').hidden, true);
        assert.equal(p.element('#account').hidden, true);
        assert.equal(p.element('#account').textContent, '');
        assert.deepEqual(p.revoked, ['blob:mock-1']);
    }
    {
        const p = page(), result = session(); result.status = 2;
        p.responses.push(result, owned());
        p.context.attempt = {controller: new AbortController(), expires: Date.now() + 30000, interval: 1000, fields: {key: 'mock-key', secret: 'mock-secret'}};
        vm.runInContext('phoneAttempt = attempt', p.context);
        await vm.runInContext('pollPhone(attempt)', p.context);
        assert.equal(p.requests[0].url.pathname, '/auth/qr/status');
        assert.equal(p.requests[1].url.pathname, '/profile/42');
        assert.equal(p.element('#download').hidden, false);
        assert.equal(p.element('#phone-session').hidden, true);
        assert.equal(p.context.attempt.controller.signal.aborted, true);
    }
    console.log('Token page identity and cancellation checks passed');
})().catch(error => { console.error(error); process.exitCode = 1; });
