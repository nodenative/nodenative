// Checks of the data that comes from the server, before the UI uses it: a field of another type is dropped, not shown
// as "undefined" or NaN.
import type { Execution, Instrument, Latency, Position, Quote } from './api';

type Shape = Record<string, 'number' | 'string'>;

function matches(value: unknown, shape: Shape): boolean {
  if (typeof value !== 'object' || value === null) return false;
  const record = value as Record<string, unknown>;
  return Object.entries(shape).every(([key, type]) => typeof record[key] === type);
}

const QuoteShape: Shape = { time: 'string', bid: 'number', ask: 'number', last: 'number', volume: 'number' };
const PositionShape: Shape = {
  time: 'string',
  qty: 'number',
  avgPrice: 'number',
  realized: 'number',
  unrealized: 'number',
};
const ExecutionShape: Shape = {
  time: 'string',
  orderId: 'number',
  price: 'number',
  qty: 'number',
  side: 'number',
  status: 'number',
  trader: 'string',
  text: 'string',
};
const LatencyShape: Shape = {
  time: 'string',
  count: 'number',
  min: 'string',
  p50: 'string',
  p99: 'string',
  max: 'string',
  mean: 'string',
  node: 'string',
  stage: 'string',
};
const InstrumentShape: Shape = {
  name: 'string',
  description: 'string',
  currency: 'string',
  refPrice: 'number',
  tick: 'number',
  lot: 'number',
};

export const isQuote = (value: unknown): value is Quote => matches(value, QuoteShape);
export const isPosition = (value: unknown): value is Position => matches(value, PositionShape);
export const isExecution = (value: unknown): value is Execution => matches(value, ExecutionShape);
export const isLatency = (value: unknown): value is Latency => matches(value, LatencyShape);
export const isInstrument = (value: unknown): value is Instrument => matches(value, InstrumentShape);
