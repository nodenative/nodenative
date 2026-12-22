import { pnl, price, qty } from '../format';
import type { DeskState } from '../useDesk';

/** The positions of the PositionKeeper node: the latest of each instrument, from the LVC node and the market stream */
export function Positions({ desk }: { desk: DeskState }) {
  const rows = Object.entries(desk.positions)
    .filter(([, p]) => p.qty !== 0 || p.realized !== 0)
    .sort(([a], [b]) => a.localeCompare(b));
  const realized = rows.reduce((sum, [, p]) => sum + p.realized, 0);
  const unrealized = rows.reduce((sum, [, p]) => sum + p.unrealized, 0);
  return (
    <section className="card">
      <h2>Positions</h2>
      {rows.length === 0 ? (
        <p className="muted">No position yet: buy or sell something.</p>
      ) : (
        <table className="grid">
          <thead>
            <tr>
              <th>Instrument</th>
              <th className="num">Quantity</th>
              <th className="num">Average</th>
              <th className="num">Unrealized</th>
              <th className="num">Realized</th>
            </tr>
          </thead>
          <tbody>
            {rows.map(([symbol, p]) => (
              <tr key={symbol}>
                <td>
                  <strong>{symbol}</strong>
                </td>
                <td className={`num ${p.qty > 0 ? 'up' : p.qty < 0 ? 'down' : ''}`}>{qty(p.qty)}</td>
                <td className="num">{p.qty === 0 ? '' : price(p.avgPrice, 4)}</td>
                <td className={`num ${p.unrealized >= 0 ? 'up' : 'down'}`}>{pnl(p.unrealized)}</td>
                <td className={`num ${p.realized >= 0 ? 'up' : 'down'}`}>{pnl(p.realized)}</td>
              </tr>
            ))}
          </tbody>
          <tfoot>
            <tr>
              <td colSpan={3}>Total</td>
              <td className={`num ${unrealized >= 0 ? 'up' : 'down'}`}>{pnl(unrealized)}</td>
              <td className={`num ${realized >= 0 ? 'up' : 'down'}`}>{pnl(realized)}</td>
            </tr>
          </tfoot>
        </table>
      )}
    </section>
  );
}
