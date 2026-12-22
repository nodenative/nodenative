import { describe, expect, it } from 'vitest';
import { LineSplitter, readStream, type StreamEvent } from './ndjson';
import { decimalsOf, micros, pnl, timeOfDay } from './format';

describe('LineSplitter', () => {
  it('keeps a line cut between chunks for the next one', () => {
    const lines = new LineSplitter();
    expect(lines.push('{"seq":1}\n{"seq"')).toEqual(['{"seq":1}']);
    expect(lines.push(':2}\n')).toEqual(['{"seq":2}']);
    expect(lines.push('\n\n')).toEqual([]);
  });
});

describe('readStream', () => {
  it('gives each event of a streamed response', async () => {
    const chunks = ['{"seq":2}\n{"seq":1,"message":"Quotes","symbol":"AAPL",', '"data":{"bid":1}}\n'];
    const body = new ReadableStream<Uint8Array>({
      start(controller) {
        for (const chunk of chunks) controller.enqueue(new TextEncoder().encode(chunk));
        controller.close();
      },
    });
    const events: StreamEvent[] = [];
    await readStream(new Response(body), (event) => events.push(event));
    expect(events).toEqual([{ seq: 2 }, { seq: 1, message: 'Quotes', symbol: 'AAPL', data: { bid: 1 } }]);
  });

  it('refuses a response that is not 200', async () => {
    await expect(readStream(new Response('no', { status: 401 }), () => {})).rejects.toThrow('HTTP 401');
  });
});

describe('format', () => {
  it('reads the durations of the engine', () => {
    expect(micros('12.473us')).toBe(12.473);
    expect(micros('800ns')).toBe(0.8);
    expect(micros('1.5ms')).toBe(1500);
    expect(micros('2s')).toBe(2e6);
    expect(micros('soon')).toBeNaN();
  });

  it('shows prices and profits', () => {
    expect(decimalsOf(0.01)).toBe(2);
    expect(decimalsOf(1)).toBe(0);
    expect(pnl(1234.5)).toBe('+1,234.50');
    expect(pnl(-3)).toBe('-3.00');
    expect(timeOfDay('2026-12-22T10:00:00.123Z')).toMatch(/^\d\d:00:00\.123$/);
  });
});
