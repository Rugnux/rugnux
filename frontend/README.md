# Jungfraujoch web frontend

The browser interface served by `jfjoch_broker` under `/frontend`: React, TypeScript, MUI, Vite.
What it shows is described in [docs/WEB_FRONTEND.md](../docs/WEB_FRONTEND.md).

## Build

Node.js 22 (22.18 or later) is needed.

```
cd frontend
npm ci
npm run build        # type check + bundle, written to dist/
```

`make frontend` in a CMake build directory does the same and adds what a release carries: the notices of
the bundled packages (`npm run licenses`), the API reference (`npm run redocly`) and the Sphinx
documentation (`npm run docs`). `make install` copies `frontend/dist` to `share/jfjoch/frontend`, and the
broker serves the directory its configuration names as `frontend_directory`.

The frontend does not build outside this repository: it bundles `docs/CHANGELOG.md` and
`docs/LICENSE.md`, and its client is generated from `broker/jfjoch_api.yaml`.

## Development

```
npm start            # http://localhost:5173/frontend/
```

The dev server serves the page only and passes every REST call on to a broker, by default
`http://localhost:5232`; set `JFJOCH_BROKER` for another one:

```
JFJOCH_BROKER=http://some-host:5232 npm start
```

A broker without detector or FPGA is started as described in
[docs/JFJOCH_BROKER.md](../docs/JFJOCH_BROKER.md).

## Checks

```
npm run check        # everything below; what CI runs
```

| Script | What it checks |
|---|---|
| `npm run lint` | `oxlint`: its correctness rules, with the React and hooks rules (`.oxlintrc.json`) |
| `npm run check:client` | `src/client` is what `broker/jfjoch_api.yaml` generates |
| `npm run build` | `tsc` (strict), then the bundle |
| `npm run licenses` | every package in the bundle has a licence text |
| `npm run check:audit` | `npm audit --omit=dev`: no known vulnerability in what is shipped |

There are no unit tests. A change to the page is looked at in a browser against a running broker.

## Generated code

`src/client/` is generated from [`broker/jfjoch_api.yaml`](../broker/jfjoch_api.yaml) with
`npm run openapi` and committed. Do not edit it: change the YAML and regenerate.
`src/version.ts` and the version in `package.json` and `package-lock.json` are written by
`update_version.sh`.

## Dependencies

- `dependencies` is what the bundle may contain; everything needed only to build, generate or check is
  in `devDependencies`. `dist/THIRD_PARTY_LICENSES.txt` is made from the packages the build has really
  put into the bundle (`dist/bundled-packages.json`).
- `plotly.js` is the cartesian bundle (`plotly.js-cartesian-dist-min` installed under that name): the
  page draws only scatter and heatmap traces.
- Two TypeScript compilers are installed on purpose: `@typescript/native` is TypeScript 7, whose `tsc`
  does the type check; `typescript` is TypeScript 6, for the tools that import the compiler's API
  (`@hey-api/openapi-ts`).
- `.npmrc` sets `ignore-scripts`: no package needs its install script.
- `overrides` in `package.json` replace three packages that the client generator pins to versions with
  known vulnerabilities; they can go when `@hey-api/openapi-ts` has moved on.
- `npm audit --omit=dev` (what reaches the browser) is expected to report nothing; so is a plain
  `npm audit` at the time of writing. A finding in a build tool concerns the build machine, which runs
  the tool on our own input only.
