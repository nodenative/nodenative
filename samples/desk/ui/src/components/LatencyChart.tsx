import { micros, timeOfDay } from '../format';
import type { DeskState } from '../useDesk';

const Width = 320;
const Height = 140;
const Pad = 36;

/**
 * The latency of the matcher (stage "order": from the read of an order to the end of its executions), as the
 * LatencyMonitor node publishes it every second (LatencyMsg): p50 and p99 of each second with orders.
 */
export function LatencyChart({ desk }: { desk: DeskState }) {
  const points = desk.latencies.filter((l) => l.count > 0);
  const last = points.at(-1);
  const max = Math.max(1, ...points.map((l) => micros(l.p99)));
  const x = (i: number) => Pad + (i / Math.max(1, points.length - 1)) * (Width - 2 * Pad);
  const y = (us: number) => Height - Pad - (us / max) * (Height - 2 * Pad);
  const line = (key: 'p50' | 'p99') =>
    points.map((l, i) => `${i === 0 ? 'M' : 'L'}${x(i).toFixed(1)},${y(micros(l[key])).toFixed(1)}`).join(' ');

  return (
    <section className="card">
      <h2>Latency of the matcher</h2>
      {last ? (
        <p className="stats">
          <Stat
            label={last.count === 1 ? 'order in the last second' : 'orders in the last second'}
            value={String(last.count)}
          />
          <Stat label="p50" value={last.p50} />
          <Stat label="p99" value={last.p99} />
          <Stat label="max" value={last.max} />
          <span className="muted">at {timeOfDay(last.time)}</span>
        </p>
      ) : (
        <p className="muted">Send orders: the LatencyMonitor node publishes their latency every second.</p>
      )}
      {points.length > 1 && (
        <svg viewBox={`0 0 ${Width} ${Height}`} className="chart" role="img" aria-label="latency p50 and p99">
          {[0, 0.5, 1].map((f) => (
            <g key={f}>
              <line x1={Pad} x2={Width - Pad} y1={y(max * f)} y2={y(max * f)} className="axis" />
              <text x={Pad - 4} y={y(max * f) + 3} className="tick" textAnchor="end">
                {(max * f).toFixed(1)}µs
              </text>
            </g>
          ))}
          <path d={line('p99')} className="p99" />
          <path d={line('p50')} className="p50" />
        </svg>
      )}
      {points.length > 1 && (
        <p className="legend">
          <span className="p50">p50</span> <span className="p99">p99</span>
        </p>
      )}
    </section>
  );
}

function Stat({ label, value }: { label: string; value: string }) {
  return (
    <span className="stat">
      <strong>{value}</strong> <span className="muted">{label}</span>
    </span>
  );
}
