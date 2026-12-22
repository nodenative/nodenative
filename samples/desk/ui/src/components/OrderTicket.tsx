import { useState, type FormEvent } from 'react';
import { Side, type Api, type User } from '../api';
import { decimalsOf, price } from '../format';
import type { DeskState } from '../useDesk';

let lastOrderId = 0;
/** A number for each order of this browser, increasing: the matcher gives it back in the executions */
function nextOrderId(): number {
  lastOrderId = Math.max(lastOrderId + 1, Date.now());
  return lastOrderId;
}

interface TicketProps {
  api: Api;
  user: User;
  desk: DeskState;
  symbol: string;
  onSymbol: (symbol: string) => void;
}

/**
 * Sends an order with POST /api/orders/Orders/SYMBOL (the MsgPublisher plugin, for the role trader). A form per
 * instrument: another one starts with its own lot and no limit.
 */
export function OrderTicket(props: TicketProps) {
  const known = props.desk.instruments.some((i) => i.name === props.symbol);
  return <TicketForm key={known ? props.symbol : ''} {...props} />;
}

function TicketForm({ api, user, desk, symbol, onSymbol }: TicketProps) {
  const instrument = desk.instruments.find((i) => i.name === symbol);
  const quote = desk.quotes[symbol];
  const [quantity, setQuantity] = useState(() => (instrument ? instrument.lot * (instrument.lot === 1 ? 100 : 10) : 0));
  const [limit, setLimit] = useState('');
  const [message, setMessage] = useState<{ text: string; error: boolean } | null>(null);
  const trader = user.roles.includes('trader');

  // Both buttons submit the form, so the browser checks the quantity (min, step) for either side
  const submit = (event: FormEvent<HTMLFormElement>) => {
    event.preventDefault();
    const submitter = (event.nativeEvent as SubmitEvent).submitter as HTMLButtonElement | null;
    void send(Number(submitter?.value ?? Side.Buy));
  };

  const send = async (side: number) => {
    const orderId = nextOrderId();
    try {
      await api.sendOrder(symbol, {
        orderId,
        side,
        qty: quantity,
        price: limit === '' ? 0 : Number(limit),
        trader: user.name,
      });
      setMessage({ text: `Order ${orderId} sent`, error: false });
    } catch (e) {
      setMessage({ text: e instanceof Error ? e.message : String(e), error: true });
    }
  };

  const decimals = instrument ? decimalsOf(instrument.tick) : 2;
  return (
    <section className="card ticket">
      <h2>Order</h2>
      <form onSubmit={submit}>
        <label>
          Instrument
          <select value={symbol} onChange={(e) => onSymbol(e.target.value)}>
            {desk.instruments.map((i) => (
              <option key={i.name} value={i.name}>
                {i.name} · {i.description}
              </option>
            ))}
          </select>
        </label>
        <div className="row">
          <label>
            Quantity
            <input
              type="number"
              min={instrument?.lot ?? 1}
              step={instrument?.lot ?? 1}
              value={quantity}
              onChange={(e) => setQuantity(Number(e.target.value))}
            />
          </label>
          <label>
            Limit <span className="muted">(empty: market)</span>
            <input
              type="number"
              step={instrument?.tick ?? 0.01}
              placeholder="market"
              value={limit}
              onChange={(e) => setLimit(e.target.value)}
            />
          </label>
        </div>
        <div className="row buttons">
          <button type="submit" className="sell" value={Side.Sell} disabled={!trader}>
            Sell {quote ? price(quote.bid, decimals) : ''}
          </button>
          <button type="submit" className="buy" value={Side.Buy} disabled={!trader}>
            Buy {quote ? price(quote.ask, decimals) : ''}
          </button>
        </div>
        {!trader && <p className="muted">The role trader sends orders: sign in as trader.</p>}
        {message && <p className={message.error ? 'error' : 'muted'}>{message.text}</p>}
      </form>
    </section>
  );
}
