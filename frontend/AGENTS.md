# AGENTS.md - web frontend

Rules for work under `frontend/`. The root `AGENTS.md` still applies (git, changelog, no sample
identities, code style); this file adds what is specific to the TypeScript subproject.

## What this is

The browser interface of `jfjoch_broker`: React 19, TypeScript (strict), MUI 9, Vite 8, Plotly
(cartesian bundle only, through `src/components/Plot.jsx`), Mol* for the structure viewer (loaded
lazily). It is a static bundle: the broker serves `frontend/dist` under `/frontend` and answers the REST
API on the same origin, so the page and the API always come from the same build.

## Commands (run in `frontend/`, Node 22)

```
npm ci                # install exactly what package-lock.json names; never `npm install` for a build
npm run check         # type check, lint, generated client, build, licence notice, audit: what CI runs
npm run build         # tsc + vite build -> dist/
npm start             # dev server on http://localhost:5173/frontend/ ; the API is proxied to
                      # $JFJOCH_BROKER (default http://localhost:5232)
npm run openapi       # regenerate src/client from ../broker/jfjoch_api.yaml
```

There are no unit tests. `npm run check` must pass; a visible change is verified by looking at the page
against a running broker (`docs/JFJOCH_BROKER.md`, "Local end-to-end run").

## Rules

- **`src/client/` is generated** from `broker/jfjoch_api.yaml`. Never edit it. An API change is made in
  the YAML, then `npm run openapi` here and the C++ model (root `AGENTS.md`, "OpenAPI is the single
  source of truth"); the YAML, both generated trees, the broker code and the page that uses them go
  into **one commit**. To change the generated code, change `openapi-ts.config.ts`.
- `src/version.ts`, the `version` in `package.json` and `package-lock.json` are written by
  `update_version.sh`. Do not bump them by hand.
- `package-lock.json` changes only when `package.json` does. A new dependency needs a reason; what is
  needed only to build (vite, typescript, generators, the linter, `@types/*`) goes in `devDependencies`.
  Every package that is imported is declared. `.npmrc` keeps install scripts off.
- Data comes through the generated TanStack Query hooks (`src/client/@tanstack/react-query.gen`) or the
  generated SDK functions; a raw `fetch` needs `authHeaders()` from `src/auth.ts`.
- Paths are relative to the Vite `base` `/frontend/`: use `import.meta.env.BASE_URL` for files in
  `public/`, never a leading `/`.
- `src/App.tsx` imports `../../docs/CHANGELOG.md` and `../../docs/LICENSE.md`: the frontend does not
  build outside this repository.
- Follow the file you are in: function components, MUI `sx`, 4-space indent, SPDX header on new files.
- Nothing here needs the C++ build. Do not run CMake, the C++ tests or the battery for a change that
  touches only `frontend/`.
