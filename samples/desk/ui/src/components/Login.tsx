import { useState, type FormEvent } from 'react';
import { Api, ApiError, type User } from '../api';

/** Asks for a user of the engine's table users, and checks it with GET /api/me (the WhoAmI plugin) */
export function Login({ onLogin }: { onLogin: (api: Api, user: User) => void }) {
  const [name, setName] = useState('trader');
  const [password, setPassword] = useState('');
  const [error, setError] = useState('');
  const [busy, setBusy] = useState(false);

  const submit = async (event: FormEvent) => {
    event.preventDefault();
    setBusy(true);
    setError('');
    const api = Api.basic(name, password);
    try {
      onLogin(api, await api.me());
    } catch (e) {
      setError(e instanceof ApiError && e.status === 401 ? 'Wrong user or password' : String(e));
    } finally {
      setBusy(false);
    }
  };

  return (
    <div className="login">
      <form className="card" onSubmit={submit}>
        <h1>
          nodenative <span className="accent">desk</span>
        </h1>
        <p className="muted">Users of desk.yaml: trader, viewer and admin, each with its name as password.</p>
        <label>
          User
          <input value={name} onChange={(e) => setName(e.target.value)} autoComplete="username" autoFocus />
        </label>
        <label>
          Password
          <input
            type="password"
            value={password}
            onChange={(e) => setPassword(e.target.value)}
            autoComplete="current-password"
          />
        </label>
        {error && <p className="error">{error}</p>}
        <button type="submit" disabled={busy || !name}>
          {busy ? 'Checking…' : 'Sign in'}
        </button>
      </form>
    </div>
  );
}
