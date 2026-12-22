// @vitest-environment jsdom
// The UI from the user's side, with the server's answers of desk.yaml faked in fetch.
import { cleanup, render, screen, within } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { App } from './App';

const users: Record<string, string[]> = { 'trader:trader': ['trader', 'viewer'], 'viewer:viewer': ['viewer'] };

const instruments = [
  { name: 'AAPL', description: 'Apple', currency: 'USD', refPrice: 195.5, tick: 0.01, lot: 1 },
  { name: 'VOD', description: 'Vodafone', currency: 'GBp', refPrice: 72.5, tick: 0.02, lot: 100 },
];
const quote = { time: '2026-12-22T10:00:00Z', bid: 196.49, ask: 196.51, last: 196.51, volume: 1200 };

interface Sent {
  url: string;
  body: unknown;
}

/** A stream that sends these lines and stays open, as the server's */
function stream(lines: unknown[]): Response {
  const body = new ReadableStream<Uint8Array>({
    start(controller) {
      controller.enqueue(new TextEncoder().encode(lines.map((l) => JSON.stringify(l) + '\n').join('')));
    },
  });
  return new Response(body, { headers: { 'Content-Type': 'application/x-ndjson' } });
}

function json(value: unknown, status = 200): Response {
  return new Response(JSON.stringify(value), { status, headers: { 'Content-Type': 'application/json' } });
}

let sent: Sent[];
let blotter: unknown[];

beforeEach(() => {
  sent = [];
  blotter = [{ seq: 0 }];
  window.history.pushState(null, '', '/');
  vi.stubGlobal(
    'fetch',
    vi.fn(async (url: string, init: RequestInit = {}) => {
      expect(init.credentials).toBe('omit'); // no login dialog of the browser
      const authorization = new Headers(init.headers).get('Authorization') ?? '';
      const roles = users[atob(authorization.replace('Basic ', ''))];
      if (!roles) return json({ error: 'unauthorized' }, 401);
      const path = url.split('?')[0];
      if (path === '/api/me') return json({ name: atob(authorization.slice(6)).split(':')[0], roles });
      if (path === '/api/ref/instruments') return json(instruments);
      if (path === '/api/latest/Quotes') return json([{ symbol: 'AAPL', version: 1, message: quote }]);
      if (path === '/api/latest/Positions') return json([]);
      if (path === '/api/stream/market') return stream([{ seq: 0 }]);
      if (path === '/api/stream/blotter') return stream(blotter);
      if (path.startsWith('/api/orders/Orders/')) {
        if (!roles.includes('trader')) return json({ error: 'forbidden' }, 403);
        sent.push({ url, body: JSON.parse(String(init.body)) });
        return json({ published: 1 });
      }
      return json({ error: 'not found' }, 404);
    }),
  );
});

afterEach(() => {
  cleanup();
  vi.unstubAllGlobals();
});

async function signIn(name: string, password: string) {
  const user = userEvent.setup();
  render(<App />);
  await user.clear(screen.getByLabelText('User'));
  await user.type(screen.getByLabelText('User'), name);
  await user.type(screen.getByLabelText('Password'), password);
  await user.click(screen.getByRole('button', { name: 'Sign in' }));
  return user;
}

describe('the desk', () => {
  it('says so when the password is wrong', async () => {
    await signIn('trader', 'nope');
    expect(await screen.findByText('Wrong user or password')).toBeTruthy();
    expect(screen.getByRole('button', { name: 'Sign in' })).toBeTruthy();
  });

  it('shows the market and sends a trader’s order', async () => {
    blotter = [
      { seq: 1 },
      {
        seq: 1,
        message: 'Executions',
        symbol: 'AAPL',
        data: { ...quote, orderId: 7, price: 196.51, qty: 100, side: 1, status: 1, trader: 'trader', text: '' },
      },
    ];
    const user = await signIn('trader', 'trader');
    const market = (await screen.findByRole('heading', { name: 'Market' })).closest('section')!;
    const row = (await within(market).findByText('AAPL')).closest('tr')!;
    expect(within(row).getByText('196.49')).toBeTruthy();
    expect(within(row).getByText('+0.51%')).toBeTruthy();
    expect(await screen.findByText('Filled')).toBeTruthy();

    await user.click(await screen.findByRole('button', { name: /^Buy 196\.51/ }));
    expect(await screen.findByText(/^Order \d+ sent$/)).toBeTruthy();
    expect(sent).toHaveLength(1);
    expect(sent[0].url).toBe('/api/orders/Orders/AAPL');
    expect(sent[0].body).toMatchObject({ side: 1, qty: 100, price: 0, trader: 'trader' });
  });

  it('sends a limit in the lots of another instrument', async () => {
    const user = await signIn('trader', 'trader');
    await screen.findByRole('option', { name: 'VOD · Vodafone' }); // the instruments came
    await user.selectOptions(screen.getByLabelText('Instrument'), 'VOD');
    expect((screen.getByLabelText('Quantity') as HTMLInputElement).value).toBe('1000');
    await user.type(screen.getByLabelText(/^Limit/), '72.5');
    await user.click(screen.getByRole('button', { name: /^Sell/ }));
    await screen.findByText(/^Order \d+ sent$/);
    expect(sent[0]).toMatchObject({ url: '/api/orders/Orders/VOD', body: { side: -1, qty: 1000, price: 72.5 } });
  });

  it('lets a viewer look, not trade', async () => {
    await signIn('viewer', 'viewer');
    expect(await screen.findByText('The role trader sends orders: sign in as trader.')).toBeTruthy();
    expect((screen.getByRole('button', { name: /^Buy/ }) as HTMLButtonElement).disabled).toBe(true);
    expect((screen.getByRole('button', { name: /^Sell/ }) as HTMLButtonElement).disabled).toBe(true);
  });

  it('goes to the page of an instrument, and back', async () => {
    const user = await signIn('trader', 'trader');
    await user.click(await screen.findByRole('link', { name: 'AAPL' }));
    expect(window.location.pathname).toBe('/instruments/AAPL');
    expect(await screen.findByRole('heading', { name: /AAPL Apple/ })).toBeTruthy();
    await user.click(screen.getByRole('link', { name: 'Desk' }));
    expect(window.location.pathname).toBe('/');
  });
});
