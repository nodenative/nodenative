import type { Api, User } from '../api';
import { decimalsOf, pnl, price, qty, timeOfDay } from '../format';
import type { DeskState } from '../useDesk';
import { Blotter } from './Blotter';
import { OrderTicket } from './OrderTicket';

/** /instruments/AAPL: an instrument, its quote and position, its executions, and a ticket for it */
export function InstrumentPage({
  api,
  user,
  desk,
  symbol,
  onSymbol,
}: {
  api: Api;
  user: User;
  desk: DeskState;
  symbol: string;
  onSymbol: (symbol: string) => void;
}) {
  const instrument = desk.instruments.find((i) => i.name === symbol);
  if (!instrument) {
    return (
      <div className="page">
        <section className="card">
          <h2>{symbol}</h2>
          <p className="muted">{desk.instruments.length === 0 ? 'Loading…' : 'No such instrument.'}</p>
        </section>
      </div>
    );
  }
  const quote = desk.quotes[symbol];
  const position = desk.positions[symbol];
  const decimals = decimalsOf(instrument.tick);
  return (
    <div className="page two">
      <div>
        <section className="card">
          <h2>
            {instrument.name} <span className="muted">{instrument.description}</span>
          </h2>
          <dl className="facts">
            <dt>Bid</dt>
            <dd className="bid">{quote ? price(quote.bid, decimals) : '—'}</dd>
            <dt>Ask</dt>
            <dd className="ask">{quote ? price(quote.ask, decimals) : '—'}</dd>
            <dt>Last</dt>
            <dd>{quote ? price(quote.last, decimals) : '—'}</dd>
            <dt>Volume</dt>
            <dd>{quote ? qty(quote.volume) : '—'}</dd>
            <dt>Quote time</dt>
            <dd>{quote ? timeOfDay(quote.time) : '—'}</dd>
            <dt>Currency, tick, lot</dt>
            <dd>
              {instrument.currency}, {instrument.tick}, {instrument.lot}
            </dd>
            <dt>Position</dt>
            <dd>{position ? `${qty(position.qty)} at ${price(position.avgPrice, 4)}` : 'none'}</dd>
            <dt>Profit</dt>
            <dd>{position ? `${pnl(position.unrealized)} open, ${pnl(position.realized)} closed` : '—'}</dd>
          </dl>
        </section>
        <Blotter desk={desk} symbol={symbol} />
      </div>
      <OrderTicket api={api} user={user} desk={desk} symbol={symbol} onSymbol={onSymbol} />
    </div>
  );
}
