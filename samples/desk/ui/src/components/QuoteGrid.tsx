import type { Instrument } from '../api';
import { decimalsOf, price, qty } from '../format';
import { navigate } from '../router';
import type { DeskState } from '../useDesk';

/** The latest quote of each instrument, from the market stream (a ConflatedDisruptor node: the latest only) */
export function QuoteGrid({
  desk,
  selected,
  onSelect,
}: {
  desk: DeskState;
  selected: string;
  onSelect: (symbol: string) => void;
}) {
  return (
    <section className="card">
      <h2>
        Market <Live on={desk.market} />
      </h2>
      <table className="grid">
        <thead>
          <tr>
            <th>Instrument</th>
            <th className="num">Bid</th>
            <th className="num">Ask</th>
            <th className="num">Last</th>
            <th className="num">Change</th>
            <th className="num">Volume</th>
          </tr>
        </thead>
        <tbody>
          {desk.instruments.map((instrument) => (
            <QuoteRow
              key={instrument.name}
              instrument={instrument}
              desk={desk}
              selected={instrument.name === selected}
              onSelect={onSelect}
            />
          ))}
        </tbody>
      </table>
    </section>
  );
}

function QuoteRow({
  instrument,
  desk,
  selected,
  onSelect,
}: {
  instrument: Instrument;
  desk: DeskState;
  selected: boolean;
  onSelect: (symbol: string) => void;
}) {
  const quote = desk.quotes[instrument.name];
  const before = desk.previous[instrument.name];
  const decimals = decimalsOf(instrument.tick);
  const mid = quote ? (quote.bid + quote.ask) / 2 : 0;
  const change = quote ? ((mid - instrument.refPrice) / instrument.refPrice) * 100 : 0;
  const direction = quote && before ? Math.sign(quote.last - before.last) : 0;
  return (
    <tr className={selected ? 'selected' : ''} onClick={() => onSelect(instrument.name)}>
      <td>
        <a
          href={`/instruments/${encodeURIComponent(instrument.name)}`}
          onClick={(e) => {
            e.preventDefault();
            navigate(`/instruments/${encodeURIComponent(instrument.name)}`);
          }}
        >
          <strong>{instrument.name}</strong>
        </a>{' '}
        <span className="muted">{instrument.description}</span>
      </td>
      <td className="num bid">{quote ? price(quote.bid, decimals) : '—'}</td>
      <td className="num ask">{quote ? price(quote.ask, decimals) : '—'}</td>
      <td
        key={quote?.time /* a new cell, so its flash runs again */}
        className={`num ${direction > 0 ? 'up flash-up' : direction < 0 ? 'down flash-down' : ''}`}
      >
        {quote ? price(quote.last, decimals) : '—'}
      </td>
      <td className={`num ${change > 0 ? 'up' : change < 0 ? 'down' : ''}`}>
        {quote ? `${change >= 0 ? '+' : ''}${change.toFixed(2)}%` : ''}
      </td>
      <td className="num muted">{quote ? qty(quote.volume) : ''}</td>
    </tr>
  );
}

export function Live({ on }: { on: boolean }) {
  return <span className={`live ${on ? 'on' : ''}`} title={on ? 'streaming' : 'reconnecting'} />;
}
