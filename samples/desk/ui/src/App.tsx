import { useState } from 'react';
import type { Api, User } from './api';
import { Blotter } from './components/Blotter';
import { InstrumentPage } from './components/InstrumentPage';
import { LatencyChart } from './components/LatencyChart';
import { Login } from './components/Login';
import { OrderTicket } from './components/OrderTicket';
import { Positions } from './components/Positions';
import { Live, QuoteGrid } from './components/QuoteGrid';
import { Reference } from './components/Reference';
import { match, navigate, usePath } from './router';
import { useDesk } from './useDesk';

interface Session {
  api: Api;
  user: User;
}

export function App() {
  const [session, setSession] = useState<Session | null>(null);
  if (!session) {
    return <Login onLogin={(api, user) => setSession({ api, user })} />;
  }
  return <Desk {...session} onLogout={() => setSession(null)} />;
}

const pages = [
  { path: '/', title: 'Desk' },
  { path: '/latency', title: 'Latency' },
  { path: '/reference', title: 'Reference data' },
];

function Desk({ api, user, onLogout }: Session & { onLogout: () => void }) {
  const desk = useDesk(api);
  const path = usePath();
  const [chosen, setChosen] = useState('');
  const symbol = chosen || desk.instruments[0]?.name || '';
  const instrument = match('/instruments/:name', path);

  let page;
  if (instrument) {
    page = <InstrumentPage api={api} user={user} desk={desk} symbol={instrument.name} onSymbol={setChosen} />;
  } else if (path === '/latency') {
    page = (
      <div className="page">
        <LatencyChart desk={desk} />
      </div>
    );
  } else if (path === '/reference') {
    page = <Reference api={api} user={user} desk={desk} />;
  } else if (path === '/') {
    page = (
      <div className="page two">
        <div>
          <QuoteGrid desk={desk} selected={symbol} onSelect={setChosen} />
          <Positions desk={desk} />
          <Blotter desk={desk} />
        </div>
        <div>
          <OrderTicket api={api} user={user} desk={desk} symbol={symbol} onSymbol={setChosen} />
          <LatencyChart desk={desk} />
        </div>
      </div>
    );
  } else {
    page = (
      <div className="page">
        <section className="card">
          <h2>Not found</h2>
          <p className="muted">No page {path}.</p>
        </section>
      </div>
    );
  }

  return (
    <>
      <header className="top">
        <span className="brand">
          nodenative <span className="accent">desk</span>
        </span>
        <nav>
          {pages.map((p) => (
            <a
              key={p.path}
              href={p.path}
              aria-current={p.path === path ? 'page' : undefined}
              onClick={(e) => {
                e.preventDefault();
                navigate(p.path);
              }}
            >
              {p.title}
            </a>
          ))}
        </nav>
        <span className="streams" title="market and blotter streams">
          <Live on={desk.market} /> <Live on={desk.blotter} />
        </span>
        <span className="user">
          {user.name} <span className="muted">{user.roles.join(', ')}</span>
        </span>
        <button className="link" onClick={onLogout}>
          Sign out
        </button>
      </header>
      {desk.error && <p className="error banner">{desk.error}</p>}
      <main>{page}</main>
    </>
  );
}
