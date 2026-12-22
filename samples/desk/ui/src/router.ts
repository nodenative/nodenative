// A small router on the history API: the paths of the UI (/, /instruments/AAPL, /latency...) are pages of the
// single page application; the StaticFile plugin (spa: true) serves index.html for each, so a reload keeps the page.
import { useEffect, useState } from 'react';

const listeners = new Set<() => void>();

export function navigate(path: string): void {
  if (path !== window.location.pathname) {
    window.history.pushState(null, '', path);
    listeners.forEach((listener) => listener());
  }
}

export function usePath(): string {
  const [path, setPath] = useState(window.location.pathname);
  useEffect(() => {
    const update = () => setPath(window.location.pathname);
    listeners.add(update);
    window.addEventListener('popstate', update);
    return () => {
      listeners.delete(update);
      window.removeEventListener('popstate', update);
    };
  }, []);
  return path;
}

/** The values of a pattern's :names in a path, or null if it doesn't match: match('/instruments/:name', path) */
export function match(pattern: string, path: string): Record<string, string> | null {
  const parts = pattern.split('/');
  const values = path.split('/');
  if (parts.length !== values.length) return null;
  const result: Record<string, string> = {};
  for (let i = 0; i < parts.length; ++i) {
    if (parts[i].startsWith(':')) {
      result[parts[i].slice(1)] = decodeURIComponent(values[i]);
    } else if (parts[i] !== values[i]) {
      return null;
    }
  }
  return result;
}
