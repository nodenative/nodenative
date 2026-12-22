// The state of the desk for one user: the latest quotes and positions, the executions and the latencies, kept up to
// date by the two streams of the engine.
import { useEffect, useState } from 'react';
import type { Api, Execution, Instrument, Latency, Position, Quote } from './api';
import { isExecution, isInstrument, isLatency, isPosition, isQuote } from './validate';

const MaxExecutions = 200;
const MaxLatencies = 120;

export interface DeskState {
  instruments: Instrument[];
  quotes: Record<string, Quote>;
  /** The quote before the latest: the grid shows whether the price went up or down */
  previous: Record<string, Quote>;
  positions: Record<string, Position>;
  /** Newest first, with their symbol */
  executions: (Execution & { symbol: string })[];
  /** Of the matcher, oldest first */
  latencies: Latency[];
  market: boolean;
  blotter: boolean;
  error?: string;
}

const empty: DeskState = {
  instruments: [],
  quotes: {},
  previous: {},
  positions: {},
  executions: [],
  latencies: [],
  market: false,
  blotter: false,
};

export function useDesk(api: Api): DeskState {
  const [state, setState] = useState<DeskState>(empty);

  useEffect(() => {
    const abort = new AbortController();
    const { signal } = abort;

    // First what there is now (reference data, latest values), then the streams for what changes
    Promise.all([api.instruments(), api.latest<unknown>('Quotes'), api.latest<unknown>('Positions')])
      .then(([instruments, quotes, positions]) => {
        if (signal.aborted) return;
        setState((s) => ({
          ...s,
          instruments: instruments.filter(isInstrument),
          quotes: {
            ...Object.fromEntries(quotes.filter((q) => isQuote(q.message)).map((q) => [q.symbol, q.message as Quote])),
            ...s.quotes,
          },
          positions: {
            ...Object.fromEntries(
              positions.filter((p) => isPosition(p.message)).map((p) => [p.symbol, p.message as Position]),
            ),
            ...s.positions,
          },
        }));
      })
      .catch((error: Error) => setState((s) => ({ ...s, error: error.message })));

    void api.follow(
      '/api/stream/market',
      ({ message, symbol, data }) => {
        if (symbol === undefined) return;
        if (message === 'Quotes' && isQuote(data)) {
          setState((s) => ({
            ...s,
            previous: s.quotes[symbol] ? { ...s.previous, [symbol]: s.quotes[symbol] } : s.previous,
            quotes: { ...s.quotes, [symbol]: data },
          }));
        } else if (message === 'Positions' && isPosition(data)) {
          setState((s) => ({ ...s, positions: { ...s.positions, [symbol]: data } }));
        }
      },
      (market) => setState((s) => ({ ...s, market })),
      signal,
    );

    void api.follow(
      '/api/stream/blotter',
      ({ message, symbol, data }) => {
        if (message === 'Executions' && isExecution(data)) {
          setState((s) => ({
            ...s,
            executions: [{ ...data, symbol: symbol ?? '' }, ...s.executions].slice(0, MaxExecutions),
          }));
        } else if (message === 'Latency' && isLatency(data)) {
          setState((s) => ({ ...s, latencies: [...s.latencies, data].slice(-MaxLatencies) }));
        }
      },
      (blotter) => setState((s) => ({ ...s, blotter })),
      signal,
      true, // the executions the server keeps (history: 1000)
    );

    return () => abort.abort();
  }, [api]);

  return state;
}
