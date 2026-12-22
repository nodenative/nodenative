// The JSON API of the desk engine (desk.yaml), with the user's credentials.
import { readStream, type StreamEvent } from './ndjson';

export interface User {
  name: string;
  roles: string[];
}

export interface Quote {
  time: string;
  bid: number;
  ask: number;
  last: number;
  volume: number;
}

export interface Position {
  time: string;
  qty: number;
  avgPrice: number;
  realized: number;
  unrealized: number;
}

export const Side = { Buy: 1, Sell: -1 } as const;
export const ExecStatus = { Accepted: 0, Filled: 1, Rejected: 2 } as const;

export interface Execution {
  time: string;
  orderId: number;
  price: number;
  qty: number;
  side: number;
  status: number;
  trader: string;
  text: string;
}

/** A LatencyMsg of the LatencyMonitor node: durations as text, e.g. "12.4us" */
export interface Latency {
  time: string;
  count: number;
  min: string;
  p50: string;
  p99: string;
  max: string;
  mean: string;
  node: string;
  stage: string;
}

export interface Instrument {
  name: string;
  description: string;
  currency: string;
  refPrice: number;
  tick: number;
  lot: number;
}

/** {"symbol": "AAPL", "version": 12, "message": {...}} of the Lvc plugin */
export interface Latest<T> {
  symbol: string;
  version: number;
  message: T;
}

export class ApiError extends Error {
  constructor(
    readonly status: number,
    message: string,
  ) {
    super(message);
  }
}

/**
 * The requests of one user. credentials: 'omit' with our own Authorization header: a browser shows its own login
 * dialog for a 401 with WWW-Authenticate: Basic only when the request includes its credentials, so a wrong password
 * goes to our login form instead.
 */
export class Api {
  constructor(private readonly authorization: string) {}

  static basic(name: string, password: string): Api {
    const bytes = new TextEncoder().encode(`${name}:${password}`);
    return new Api(`Basic ${btoa(String.fromCharCode(...bytes))}`);
  }

  fetch(path: string, init: RequestInit = {}): Promise<Response> {
    return fetch(path, {
      ...init,
      credentials: 'omit',
      headers: { ...init.headers, Authorization: this.authorization },
    });
  }

  async json<T>(path: string, init: RequestInit = {}): Promise<T> {
    const response = await this.fetch(path, init);
    const body = await response.json().catch(() => ({}));
    if (!response.ok) {
      throw new ApiError(response.status, (body as { error?: string }).error ?? `HTTP ${response.status}`);
    }
    return body as T;
  }

  me(): Promise<User> {
    return this.json<User>('/api/me');
  }

  latest<T>(message: string): Promise<Latest<T>[]> {
    return this.json<Latest<T>[]>(`/api/latest/${message}`);
  }

  instruments(): Promise<Instrument[]> {
    return this.json<Instrument[]>('/api/ref/instruments');
  }

  sendOrder(symbol: string, order: { orderId: number; side: number; qty: number; price: number; trader: string }) {
    return this.json<{ published: number }>(`/api/orders/Orders/${encodeURIComponent(symbol)}`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(order),
    });
  }

  /**
   * Follows a stream of the MsgSubscriber plugin until the signal aborts: reconnects after an error or the end, and
   * asks for the events after the last one it saw, so none is missed while the server keeps them. With history, the
   * first request asks for every event the server still has.
   */
  async follow(
    path: string,
    onEvent: (event: StreamEvent) => void,
    onState: (connected: boolean) => void,
    signal: AbortSignal,
    history = false,
  ): Promise<void> {
    let after: number | undefined = history ? 0 : undefined;
    while (!signal.aborted) {
      try {
        const url = after !== undefined ? `${path}?after=${after}` : path;
        const response = await this.fetch(url, { signal, headers: { Accept: 'application/x-ndjson' } });
        onState(true);
        await readStream(response, (event) => {
          if (event.message !== undefined) after = event.seq;
          onEvent(event);
        });
      } catch (error) {
        if (signal.aborted) return;
        console.warn(path, error);
      }
      onState(false);
      await new Promise((resolve) => setTimeout(resolve, 1000));
    }
  }
}
