import { ExecStatus, Side } from '../api';
import { price, qty, timeOfDay } from '../format';
import type { DeskState } from '../useDesk';
import { Live } from './QuoteGrid';

const statusText: Record<number, string> = {
  [ExecStatus.Accepted]: 'Accepted',
  [ExecStatus.Filled]: 'Filled',
  [ExecStatus.Rejected]: 'Rejected',
};

/** Every execution of the matcher, newest first: the blotter stream (a Disruptor node, nothing conflated) */
export function Blotter({ desk, symbol }: { desk: DeskState; symbol?: string }) {
  const executions = symbol ? desk.executions.filter((e) => e.symbol === symbol) : desk.executions;
  return (
    <section className="card">
      <h2>
        Executions <Live on={desk.blotter} />
      </h2>
      {executions.length === 0 ? (
        <p className="muted">None yet.</p>
      ) : (
        <div className="scroll">
          <table className="grid">
            <thead>
              <tr>
                <th>Time</th>
                <th>Order</th>
                <th>Instrument</th>
                <th>Side</th>
                <th className="num">Quantity</th>
                <th className="num">Price</th>
                <th>Status</th>
                <th>Trader</th>
              </tr>
            </thead>
            <tbody>
              {executions.map((e) => (
                <tr key={`${e.orderId}-${e.status}`} className={e.status === ExecStatus.Rejected ? 'rejected' : ''}>
                  <td className="muted">{timeOfDay(e.time)}</td>
                  <td className="muted">{e.orderId % 1_000_000}</td>
                  <td>{e.symbol || '—'}</td>
                  <td className={e.side === Side.Buy ? 'up' : 'down'}>{e.side === Side.Buy ? 'Buy' : 'Sell'}</td>
                  <td className="num">{qty(e.qty)}</td>
                  <td className="num">{e.price === 0 ? 'market' : price(e.price, 2)}</td>
                  <td title={e.text}>
                    <span className={`status s${e.status}`}>{statusText[e.status] ?? e.status}</span>
                    {e.text && <span className="muted"> {e.text}</span>}
                  </td>
                  <td className="muted">{e.trader}</td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      )}
    </section>
  );
}
