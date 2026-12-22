import { defineConfig } from 'vite';
import react from '@vitejs/plugin-react';

// npm run dev: the UI on http://localhost:5173, the API of the desk engine (desk.yaml, port 8080) behind /api
export default defineConfig({
  plugins: [react()],
  server: { proxy: { '/api': 'http://127.0.0.1:8080' } },
  build: { outDir: 'dist', emptyOutDir: true },
});
