import { useEffect, useState, type FormEvent } from 'react';
import type { Api, User } from '../api';
import { price } from '../format';
import type { DeskState } from '../useDesk';

interface SymbolInfo {
  type: string;
  version: number;
  size: number;
  capacity: number;
}

interface SymbolList {
  size: number;
  symbols: { id: number; symbol: { name: string } }[];
  next?: number;
}

/**
 * Reference data: the table instruments (the Table plugin, GET /api/ref/instruments), and the symbol table main (the
 * Symbols plugin): its size, its symbols and their IDs. An admin adds a symbol (POST /api/admin/symbols).
 */
export function Reference({ api, user, desk }: { api: Api; user: User; desk: DeskState }) {
  const [info, setInfo] = useState<SymbolInfo | null>(null);
  const [list, setList] = useState<SymbolList | null>(null);
  const [error, setError] = useState('');
  const [version, setVersion] = useState(0); // a new symbol: read again

  useEffect(() => {
    let current = true;
    Promise.all([
      api.json<SymbolInfo>('/api/symbols/main'),
      api.json<SymbolList>('/api/symbols/main/symbols?limit=100'),
    ])
      .then(([i, l]) => {
        if (current) {
          setInfo(i);
          setList(l);
        }
      })
      .catch((e: Error) => current && setError(e.message));
    return () => {
      current = false;
    };
  }, [api, version]);

  return (
    <div className="page">
      <section className="card">
        <h2>Instruments</h2>
        <p className="muted">
          The table <code>instruments</code> of desk.yaml (instruments.csv), from <code>GET /api/ref/instruments</code>.
        </p>
        <table className="grid">
          <thead>
            <tr>
              <th>Name</th>
              <th>Description</th>
              <th>Currency</th>
              <th className="num">Reference price</th>
              <th className="num">Tick</th>
              <th className="num">Lot</th>
            </tr>
          </thead>
          <tbody>
            {desk.instruments.map((i) => (
              <tr key={i.name}>
                <td>
                  <strong>{i.name}</strong>
                </td>
                <td>{i.description}</td>
                <td>{i.currency}</td>
                <td className="num">{price(i.refPrice)}</td>
                <td className="num">{i.tick}</td>
                <td className="num">{i.lot}</td>
              </tr>
            ))}
          </tbody>
        </table>
      </section>
      <section className="card">
        <h2>Symbols</h2>
        {error && <p className="error">{error}</p>}
        {info && (
          <p className="muted">
            Symbol table <code>{info.type}</code> v{info.version}: {info.size} of {info.capacity} symbols, from{' '}
            <code>GET /api/symbols/main</code>. A symbol has the same ID in every node and every request.
          </p>
        )}
        {list && (
          <ul className="symbols">
            {list.symbols.map(({ id, symbol }) => (
              <li key={id}>
                <span className="muted">#{id}</span> {symbol.name}
              </li>
            ))}
          </ul>
        )}
        {user.roles.includes('admin') ? (
          <AddSymbol api={api} onAdded={() => setVersion((v) => v + 1)} />
        ) : (
          <p className="muted">An admin adds symbols here.</p>
        )}
      </section>
    </div>
  );
}

function AddSymbol({ api, onAdded }: { api: Api; onAdded: () => void }) {
  const [name, setName] = useState('');
  const [message, setMessage] = useState('');

  const submit = async (event: FormEvent) => {
    event.preventDefault();
    try {
      const answer = await api.json<{ id: number; created: boolean }>('/api/admin/symbols/main/symbols', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name }),
      });
      setMessage(answer.created ? `${name} added: #${answer.id}` : `${name} is #${answer.id} already`);
      setName('');
      onAdded();
    } catch (e) {
      setMessage(e instanceof Error ? e.message : String(e));
    }
  };

  return (
    <form className="row" onSubmit={submit}>
      <label>
        New symbol
        <input value={name} onChange={(e) => setName(e.target.value)} placeholder="IBM" />
      </label>
      <button type="submit" disabled={!name}>
        Add
      </button>
      {message && <span className="muted">{message}</span>}
    </form>
  );
}
