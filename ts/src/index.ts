export interface CapabilityParamSpec {
    name: string;
    type: 'string' | 'number' | 'boolean' | 'array' | 'object';
    description?: string;
    required?: boolean;
    default?: unknown;
}

export interface CapabilitySpec {
    action: string;
    title?: string;
    description: string;
    mutating?: boolean;
    params?: CapabilityParamSpec[];
}

export interface PataskBridgeOptions {
    pluginName: string;
    pluginKind?: string;
    pluginVersion?: string;
    hostName?: string;
    deviceName?: string;
    apiBaseUrl?: string;
    apiPrefix?: string; // "/api/bridge" (canonical default) or "/api/vst" (legacy alias)
    controlMode?: 'suggest' | 'assisted' | 'autonomous';
    sessionToken?: string;
    onOpenVerifyUrl?: (verifyUrl: string, userCode: string) => void;
    onStateChange?: (state: 'disconnected' | 'pairing' | 'connected' | 'error', detail?: string) => void;
}

export type CommandHandler = (params: Record<string, any>) => Promise<Record<string, any>> | Record<string, any>;

const MAX_HTTP_RESPONSE_CHARS = 4 * 1024 * 1024;
const MAX_WS_FRAME_CHARS = 128 * 1024;
const MAX_ARTIFACT_BYTES = 15 * 1024 * 1024;
const SAFE_CMD_ID_RE = /^[A-Za-z0-9_-]{1,128}$/;
const SAFE_API_PREFIX_RE = /^\/[A-Za-z0-9/_-]{1,128}$/;
const SAFE_HOST_RE = /^[a-z0-9.-]+$/;

function isSafeBearerToken(tok: unknown): tok is string {
    if (typeof tok !== 'string' || !tok || tok.length > 4096) return false;
    for (let i = 0; i < tok.length; i++) {
        const code = tok.charCodeAt(i);
        if (code < 0x21 || code > 0x7e) return false;
    }
    return true;
}

function isSafeCommandId(cid: unknown): cid is string {
    return typeof cid === 'string' && SAFE_CMD_ID_RE.test(cid);
}

function isLocalhostBridgeUrl(rawUrl: string): boolean {
    try {
        const parsed = new URL((rawUrl || '').trim());
        const host = parsed.hostname.toLowerCase();
        return host === 'localhost' || host === '127.0.0.1';
    } catch {
        return false;
    }
}

export function isSafeBridgeUrl(rawUrl: string, allowQueryOrFragment = true): boolean {
    const clean = (rawUrl || '').trim();
    if (!clean || clean.length > 2048) return false;
    for (let i = 0; i < clean.length; i++) {
        const code = clean.charCodeAt(i);
        if (code <= 0x20 || code >= 0x7f || clean[i] === '\\') return false;
    }
    const schemeSep = clean.indexOf('://');
    if (schemeSep <= 0) return false;
    const afterScheme = clean.slice(schemeSep + 3);
    const authEnd = afterScheme.search(/[/?#]/);
    const authority = authEnd === -1 ? afterScheme : afterScheme.slice(0, authEnd);
    // Explicitly reject any '@' in authority (catches empty-userinfo bypasses like http://@localhost:8000)
    if (authority.includes('@')) return false;

    if (!allowQueryOrFragment && (clean.includes('?') || clean.includes('#'))) {
        return false;
    }

    try {
        const parsed = new URL(clean);
        if (parsed.username || parsed.password) return false;
        const proto = parsed.protocol.toLowerCase();
        const host = parsed.hostname.toLowerCase();
        if (!host || !SAFE_HOST_RE.test(host)) return false;
        if (proto === 'https:') return true;
        if (proto === 'http:' && (host === 'localhost' || host === '127.0.0.1')) return true;
        return false;
    } catch {
        return false;
    }
}

export function isSafeDerivedBrowserUrl(
    apiBaseUrl: string,
    candidateUrl: string,
    allowQueryOrFragment = true
): boolean {
    if (!isSafeBridgeUrl(candidateUrl, allowQueryOrFragment)) return false;
    // Prevent remote HTTPS servers from directing the local browser to localhost/127.0.0.1 (CSRF)
    if (!isLocalhostBridgeUrl(apiBaseUrl) && isLocalhostBridgeUrl(candidateUrl)) return false;
    return true;
}

export class PataskBridgeClient {
    private apiBaseUrl: string;
    private apiPrefix: string;
    private frontendUrl: string;
    private token: string | null;
    private running = false;
    private commands = new Map<string, { spec: CapabilitySpec; handler: CommandHandler }>();
    private pendingSuggestions: Array<{ action: string; params: Record<string, any>; title: string }> = [];
    private capsRevision = 1;
    private capsSentRevision = 0;
    private stateBuilder: (() => Record<string, any>) | null = null;
    private ws: WebSocket | null = null;

    constructor(private readonly opts: PataskBridgeOptions) {
        const envUrl =
            typeof globalThis !== 'undefined' && (globalThis as any).process?.env?.PATASK_API_URL
                ? String((globalThis as any).process.env.PATASK_API_URL).trim()
                : '';
        const resolvedUrl = (opts.apiBaseUrl || envUrl || 'https://api.patask.app').replace(/\/+$/, '');
        if (!isSafeBridgeUrl(resolvedUrl, false)) {
            throw new Error(
                `Insecure PaTask bridge URL '${resolvedUrl}': HTTPS required (HTTP only allowed for localhost/127.0.0.1).`
            );
        }
        this.apiBaseUrl = resolvedUrl;

        const rawPrefix = (opts.apiPrefix || '/api/bridge').trim().replace(/\/+$/, '');
        const normalizedPrefix = rawPrefix.startsWith('/') ? rawPrefix : `/${rawPrefix}`;
        if (normalizedPrefix.includes('..') || !SAFE_API_PREFIX_RE.test(normalizedPrefix)) {
            throw new Error(`Invalid PaTask API prefix '${rawPrefix}'.`);
        }
        this.apiPrefix = normalizedPrefix;

        this.frontendUrl = isLocalhostBridgeUrl(this.apiBaseUrl)
            ? 'http://localhost:5173'
            : 'https://patask.app';

        if (opts.sessionToken) {
            if (!isSafeBearerToken(opts.sessionToken)) {
                throw new Error('Invalid PaTask sessionToken format.');
            }
            this.token = opts.sessionToken;
        } else {
            this.token = null;
        }
    }

    registerCommand(spec: CapabilitySpec, handler: CommandHandler): void {
        this.commands.set(spec.action, { spec, handler });
        this.capsRevision += 1;
    }

    setStateBuilder(builder: () => Record<string, any>): void {
        this.stateBuilder = builder;
    }

    getCapabilities(): CapabilitySpec[] {
        const list = Array.from(this.commands.values()).map((c) => c.spec);
        if (!this.commands.has('batch.run')) {
            list.push({
                action: 'batch.run',
                title: 'Run Command Batch',
                description: 'Execute multiple tool commands sequentially in a single round-trip.',
                mutating: false,
                params: [
                    { name: 'commands', type: 'array', description: 'Array of { action, params } command objects', required: true },
                    { name: 'stop_on_error', type: 'boolean', description: 'Stop remaining steps if one fails', default: true },
                ],
            });
        }
        return list;
    }

    getToken(): string | null {
        return this.token;
    }

    getFrontendUrl(): string {
        return this.frontendUrl;
    }

    async disconnect(): Promise<void> {
        const oldTok = this.token;
        this.stop();
        this.token = null;
        this.capsSentRevision = 0;
        if (oldTok && isSafeBearerToken(oldTok)) {
            try {
                await this.postJson(`${this.apiPrefix}/disconnect`, {}, oldTok, 3000);
            } catch {
                // best-effort server disconnect
            }
        }
        this.opts.onStateChange?.('disconnected', 'Disconnected');
    }

    async uploadArtifact(
        filename: string,
        contentBase64: string,
        opts: { kind?: string; contentType?: string; metadata?: Record<string, any> } = {}
    ): Promise<Record<string, any>> {
        if (!this.token) throw new Error('Not connected to PaTask.');
        const cleanB64 = String(contentBase64 || '').trim();
        const approxBytes = Math.floor((cleanB64.length * 3) / 4);
        if (!cleanB64 || approxBytes > MAX_ARTIFACT_BYTES) {
            throw new Error('Artifact payload must be between 1 byte and 15 MB.');
        }
        const res = await this.postJson<Record<string, any>>(
            `${this.apiPrefix}/artifacts/upload`,
            {
                filename,
                content_base64: cleanB64,
                content_type: opts.contentType || 'application/octet-stream',
                kind: opts.kind || 'artifact',
                metadata: opts.metadata || {},
            },
            this.token,
            25000
        );
        if (res.status < 200 || res.status >= 300) {
            throw new Error(`Artifact upload failed: HTTP ${res.status}`);
        }
        return res.data;
    }

    private async postJson<T = any>(
        path: string,
        body: unknown,
        bearer?: string,
        timeoutMs = 15000
    ): Promise<{ status: number; data: T }> {
        const fullUrl = `${this.apiBaseUrl}${path}`;
        if (!isSafeBridgeUrl(fullUrl, true)) {
            throw new Error('Refused to send bridge request to unsafe URL.');
        }
        const headers: Record<string, string> = {
            'Content-Type': 'application/json',
            Accept: 'application/json',
        };
        if (bearer) {
            if (!isSafeBearerToken(bearer)) {
                throw new Error('Invalid bearer token.');
            }
            headers.Authorization = `Bearer ${bearer}`;
        }
        const signal =
            typeof AbortSignal !== 'undefined' && typeof (AbortSignal as any).timeout === 'function'
                ? (AbortSignal as any).timeout(Math.max(1000, timeoutMs))
                : undefined;

        const res = await fetch(fullUrl, {
            method: 'POST',
            headers,
            body: JSON.stringify(body),
            redirect: 'error',
            signal,
        });
        const text = await res.text();
        if (text.length > MAX_HTTP_RESPONSE_CHARS) {
            throw new Error('Bridge HTTP response exceeded 4 MB safety limit.');
        }
        let parsed: any = {};
        if (text) {
            try {
                parsed = JSON.parse(text);
            } catch {
                parsed = { detail: text.slice(0, 512) };
            }
        }
        return { status: res.status, data: parsed as T };
    }

    async pair(): Promise<{ token: string; sessionId: string }> {
        this.opts.onStateChange?.('pairing', 'Initializing pairing...');
        const init = await this.postJson<{
            device_code: string;
            user_code: string;
            verify_url: string;
            expires_in: number;
        }>(
            `${this.apiPrefix}/pair/init`,
            {
                plugin_name: this.opts.pluginName,
                plugin_version: this.opts.pluginVersion || '0.3.1',
                host_name: this.opts.hostName || 'Host',
                device_name: this.opts.deviceName || 'Desktop',
            },
            undefined,
            10000
        );
        if (init.status < 200 || init.status >= 300) {
            this.opts.onStateChange?.('error', `Pair init HTTP ${init.status}`);
            throw new Error(`PaTask pair init failed: HTTP ${init.status}`);
        }

        if (isSafeDerivedBrowserUrl(this.apiBaseUrl, init.data.verify_url, true)) {
            this.opts.onOpenVerifyUrl?.(init.data.verify_url, init.data.user_code);
        }
        this.opts.onStateChange?.('pairing', `Waiting: ${init.data.user_code}`);

        const deadline = Date.now() + (init.data.expires_in || 600) * 1000;
        while (Date.now() < deadline) {
            const poll = await this.postJson<{
                status: string;
                token?: string;
                session_id?: string;
                frontend_url?: string;
            }>(`${this.apiPrefix}/pair/poll`, { device_code: init.data.device_code }, undefined, 8000);
            if (poll.status === 200 && poll.data.status === 'authorized' && isSafeBearerToken(poll.data.token)) {
                this.token = poll.data.token;
                if (poll.data.frontend_url && isSafeDerivedBrowserUrl(this.apiBaseUrl, poll.data.frontend_url, false)) {
                    this.frontendUrl = poll.data.frontend_url.replace(/\/+$/, '');
                }
                this.capsSentRevision = 0;
                this.opts.onStateChange?.('connected', 'Connected');
                return { token: this.token, sessionId: poll.data.session_id || '' };
            }
            if (poll.data.status === 'expired' || poll.data.status === 'consumed' || poll.data.status === 'not_found') {
                throw new Error(`PaTask pairing ended with status: ${poll.data.status}`);
            }
            await new Promise((r) => setTimeout(r, 1500));
        }
        throw new Error('PaTask pairing timed out.');
    }

    private async executeSingle(
        action: string,
        params: Record<string, any>,
        forceApply = false
    ): Promise<{ ok: boolean; result: Record<string, any>; error?: string }> {
        const safeParams = params && typeof params === 'object' && !Array.isArray(params) ? params : {};

        if (action === 'batch.run') {
            const steps = (Array.isArray(safeParams.commands) ? safeParams.commands : []).slice(0, 32);
            const stopOnError = safeParams.stop_on_error !== false;
            const outSteps: Array<Record<string, any>> = [];
            let succeeded = 0;
            let failed = 0;
            for (const step of steps) {
                if (!step || typeof step !== 'object') continue;
                const subAction = String(step.action || '').trim();
                if (!subAction || subAction === 'batch.run') continue;
                const subParams = step.params && typeof step.params === 'object' && !Array.isArray(step.params)
                    ? step.params
                    : {};
                const r = await this.executeSingle(subAction, subParams, forceApply);
                outSteps.push({ action: subAction, ...r });
                if (r.ok) succeeded += 1;
                else {
                    failed += 1;
                    if (stopOnError) break;
                }
            }
            return {
                ok: failed === 0,
                result: { succeeded, failed, steps: outSteps },
                error: failed === 0 ? undefined : `Batch completed with ${failed} failed step(s).`,
            };
        }
        const entry = this.commands.get(action);
        if (!entry) return { ok: false, result: {}, error: `Unknown command '${action}'` };
        if (entry.spec.mutating && (this.opts.controlMode || 'assisted') === 'suggest' && !forceApply) {
            this.pendingSuggestions.push({ action, params: { ...safeParams }, title: entry.spec.title || action });
            if (this.pendingSuggestions.length > 32) this.pendingSuggestions.shift();
            return {
                ok: true,
                result: { staged: true, queued_count: this.pendingSuggestions.length, action },
            };
        }
        try {
            const result = await entry.handler(safeParams);
            return { ok: true, result };
        } catch (err: any) {
            return { ok: false, result: {}, error: err?.message || String(err) };
        }
    }

    getPendingSuggestions(): Array<{ action: string; params: Record<string, any>; title: string }> {
        return [...this.pendingSuggestions];
    }

    async applyPendingSuggestions(): Promise<number> {
        const batch = this.pendingSuggestions.splice(0, this.pendingSuggestions.length);
        let applied = 0;
        for (const item of batch) {
            const r = await this.executeSingle(item.action, item.params, true);
            if (r.ok) applied += 1;
        }
        return applied;
    }

    async startLoop(waitSeconds = 5): Promise<void> {
        if (!this.token) throw new Error('Call pair() or provide sessionToken first.');
        const clampedWait = Number.isFinite(waitSeconds) ? Math.min(60, Math.max(0, waitSeconds)) : 5;
        this.running = true;
        let consecutiveErrors = 0;
        while (this.running && this.token) {
            const activeTok = this.token;
            try {
                const extra = this.stateBuilder ? this.stateBuilder() : {};
                const sendingCaps = this.capsRevision !== this.capsSentRevision;
                const pollBody: Record<string, any> = {
                    ...extra,
                    plugin_name: this.opts.pluginName,
                    plugin_version: this.opts.pluginVersion || '0.3.1',
                    plugin_kind: this.opts.pluginKind || 'tool',
                    host_name: this.opts.hostName || 'Host',
                    control_mode: this.opts.controlMode || 'assisted',
                    wait_seconds: clampedWait,
                };
                if (sendingCaps) pollBody.capabilities = this.getCapabilities();

                const res = await this.postJson<{
                    frontend_url?: string;
                    commands?: Array<{ id: string; action: string; params?: Record<string, any> }>;
                }>(`${this.apiPrefix}/poll`, pollBody, activeTok, (clampedWait + 7) * 1000);

                if (res.status === 401) {
                    consecutiveErrors = 0;
                    this.capsSentRevision = 0;
                    if (this.token === activeTok) {
                        this.token = null;
                    }
                    this.opts.onStateChange?.('disconnected', 'Session revoked');
                    break;
                }
                if (res.status >= 200 && res.status < 300) {
                    if (sendingCaps) this.capsSentRevision = this.capsRevision;
                    if (
                        res.data?.frontend_url &&
                        isSafeDerivedBrowserUrl(this.apiBaseUrl, res.data.frontend_url, false)
                    ) {
                        this.frontendUrl = res.data.frontend_url.replace(/\/+$/, '');
                    }
                    consecutiveErrors = 0;
                    this.opts.onStateChange?.('connected', 'Connected');
                    const cmds = Array.isArray(res.data?.commands) ? res.data.commands : [];
                    for (const cmd of cmds) {
                        if (!this.running || !this.token) break;
                        if (!isSafeCommandId(cmd?.id) || typeof cmd?.action !== 'string' || !cmd.action.trim()) {
                            continue;
                        }
                        const { ok, result, error } = await this.executeSingle(cmd.action.trim(), cmd.params || {});
                        if (!this.running || !this.token) break;
                        const resPayload = { ok, result, error };
                        let needsRetry = false;
                        try {
                            const postRes = await this.postJson(
                                `${this.apiPrefix}/commands/${cmd.id}/result`,
                                resPayload,
                                this.token,
                                10000
                            );
                            needsRetry = postRes.status >= 500;
                        } catch {
                            needsRetry = true;
                        }
                        if (needsRetry && this.running && this.token) {
                            await new Promise((r) => setTimeout(r, 300));
                            if (this.running && this.token) {
                                try {
                                    await this.postJson(
                                        `${this.apiPrefix}/commands/${cmd.id}/result`,
                                        resPayload,
                                        this.token,
                                        10000
                                    );
                                } catch {
                                    // swallow transient retry error; next poll keeps session alive
                                }
                            }
                        }
                    }
                } else {
                    this.capsSentRevision = 0;
                    consecutiveErrors = Math.min(consecutiveErrors + 1, 5);
                    const backoffMs = Math.min(30000, 2000 * (1 << (consecutiveErrors - 1)));
                    this.opts.onStateChange?.('error', 'Reconnecting...');
                    await new Promise((r) => setTimeout(r, backoffMs));
                }
            } catch {
                this.capsSentRevision = 0;
                consecutiveErrors = Math.min(consecutiveErrors + 1, 5);
                const backoffMs = Math.min(30000, 2000 * (1 << (consecutiveErrors - 1)));
                this.opts.onStateChange?.('error', 'Reconnecting...');
                await new Promise((r) => setTimeout(r, backoffMs));
            }
        }
    }

    /**
     * Low-latency WebSocket transport (<30ms command push) with transparent fallback to HTTP long-polling.
     * Auth is sent in the first JSON frame (never in URL query parameters).
     */
    async startWebSocketLoop(heartbeatIntervalMs = 10000, fallbackWaitSeconds = 5): Promise<void> {
        if (!this.token) throw new Error('Call pair() or provide sessionToken first.');
        const WsCtor = (globalThis as any).WebSocket as (typeof WebSocket | undefined);
        if (!WsCtor) {
            return this.startLoop(fallbackWaitSeconds);
        }

        const wsBase = this.apiBaseUrl.replace(/^https:\/\//i, 'wss://').replace(/^http:\/\//i, 'ws://');
        const wsUrl = `${wsBase}${this.apiPrefix}/ws`;
        this.running = true;

        const runSingleWsSession = (): Promise<'revoked' | 'fallback' | 'stopped'> =>
            new Promise((resolve) => {
                let settled = false;
                let authenticated = false;
                let hbTimer: ReturnType<typeof setInterval> | null = null;
                let sock: WebSocket | null = null;

                const finish = (outcome: 'revoked' | 'fallback' | 'stopped') => {
                    if (settled) return;
                    settled = true;
                    authenticated = false;
                    if (hbTimer) {
                        clearInterval(hbTimer);
                        hbTimer = null;
                    }
                    if (sock && this.ws === sock) {
                        this.ws = null;
                    }
                    resolve(outcome);
                };

                try {
                    sock = new WsCtor(wsUrl);
                    this.ws = sock;

                    const sendHeartbeat = () => {
                        if (!sock || sock.readyState !== 1 || !this.running || !this.token) return;
                        const extra = this.stateBuilder ? this.stateBuilder() : {};
                        const sendingCaps = this.capsRevision !== this.capsSentRevision;
                        const statePayload: Record<string, any> = {
                            ...extra,
                            plugin_name: this.opts.pluginName,
                            plugin_version: this.opts.pluginVersion || '0.3.1',
                            plugin_kind: this.opts.pluginKind || 'tool',
                            host_name: this.opts.hostName || 'Host',
                            control_mode: this.opts.controlMode || 'assisted',
                        };
                        if (sendingCaps) {
                            statePayload.capabilities = this.getCapabilities();
                            this.capsSentRevision = this.capsRevision;
                        }
                        sock.send(JSON.stringify({ type: 'heartbeat', state: statePayload }));
                    };

                    sock.onopen = () => {
                        if (!sock || !this.running || !this.token) {
                            try {
                                sock?.close(1000, 'Client stopped');
                            } catch {
                                // ignore
                            }
                            return finish('stopped');
                        }
                        sock.send(JSON.stringify({ type: 'auth', token: this.token }));
                    };

                    sock.onmessage = async (event: MessageEvent) => {
                        try {
                            if (!this.running || !this.token) return;
                            const raw = typeof event.data === 'string' ? event.data : String(event.data || '');
                            if (!raw || raw.length > MAX_WS_FRAME_CHARS) return;
                            const msg = JSON.parse(raw);
                            if (!msg || typeof msg !== 'object') return;

                            if (msg.type === 'ready') {
                                authenticated = true;
                                if (
                                    msg.frontend_url &&
                                    isSafeDerivedBrowserUrl(this.apiBaseUrl, String(msg.frontend_url), false)
                                ) {
                                    this.frontendUrl = String(msg.frontend_url).replace(/\/+$/, '');
                                }
                                this.opts.onStateChange?.('connected', 'Connected (WebSocket)');
                                sendHeartbeat();
                                if (hbTimer) clearInterval(hbTimer);
                                hbTimer = setInterval(sendHeartbeat, Math.max(3000, heartbeatIntervalMs));
                            } else if (
                                authenticated &&
                                msg.type === 'command' &&
                                isSafeCommandId(msg.id) &&
                                typeof msg.action === 'string' &&
                                msg.action.trim()
                            ) {
                                const { ok, result, error } = await this.executeSingle(
                                    msg.action.trim(),
                                    msg.params || {}
                                );
                                if (sock && sock.readyState === 1 && this.running && this.token) {
                                    sock.send(JSON.stringify({ type: 'command_result', id: msg.id, ok, result, error }));
                                }
                            }
                        } catch {
                            // ignore malformed frame
                        }
                    };

                    sock.onclose = (ev: CloseEvent) => {
                        if (!this.running) return finish('stopped');
                        if (ev.code === 4401) {
                            this.token = null;
                            this.capsSentRevision = 0;
                            this.opts.onStateChange?.('disconnected', 'Session revoked');
                            return finish('revoked');
                        }
                        finish('fallback');
                    };

                    sock.onerror = () => {
                        try {
                            sock?.close();
                        } catch {
                            // ignore
                        }
                        finish('fallback');
                    };
                } catch {
                    finish('fallback');
                }
            });

        const outcome = await runSingleWsSession();
        if (outcome === 'fallback' && this.running && this.token) {
            this.capsSentRevision = 0;
            return this.startLoop(fallbackWaitSeconds);
        }
    }

    stop(): void {
        this.running = false;
        if (this.ws) {
            try {
                this.ws.close(1000, 'Client stopped');
            } catch {
                // ignore
            }
            this.ws = null;
        }
    }
}
