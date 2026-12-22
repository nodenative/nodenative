// Numbers and times as the desk shows them.

/** The decimals of a tick: 0.01 → 2, 0.02 → 2, 1 → 0 */
export function decimalsOf(tick: number): number {
  const text = String(tick);
  const dot = text.indexOf('.');
  return dot < 0 ? 0 : text.length - dot - 1;
}

export function price(value: number, decimals = 2): string {
  return value.toLocaleString('en-US', { minimumFractionDigits: decimals, maximumFractionDigits: decimals });
}

export function qty(value: number): string {
  return value.toLocaleString('en-US');
}

/** A profit with its sign: +1,234.50 */
export function pnl(value: number): string {
  const text = price(Math.abs(value));
  return value > 0 ? `+${text}` : value < 0 ? `-${text}` : text;
}

/** The time of day of an ISO timestamp, with milliseconds: 10:00:00.123 */
export function timeOfDay(iso: string): string {
  const date = new Date(iso);
  return Number.isNaN(date.getTime())
    ? ''
    : date.toLocaleTimeString('en-GB', { hour12: false }) + '.' + String(date.getMilliseconds()).padStart(3, '0');
}

/** A duration of the engine ("12.473us", "1.2ms", "0.5s", "800ns") in microseconds */
export function micros(duration: string): number {
  const match = /^([\d.]+)(ns|us|ms|s)$/.exec(duration);
  if (!match) return NaN;
  const value = Number(match[1]);
  switch (match[2]) {
    case 'ns':
      return value / 1000;
    case 'us':
      return value;
    case 'ms':
      return value * 1000;
    default:
      return value * 1e6;
  }
}
