/*
 * SPDX-FileCopyrightText: 2024 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
 * SPDX-License-Identifier: GPL-3.0-only
 */

import { defineConfig, Plugin } from 'vite'
import react from '@vitejs/plugin-react'

// Writes dist/bundled-packages.json: the directories of the npm packages whose code is in the bundle
// (what is left of them after tree shaking). `npm run licenses` makes the third-party notice from it.
function bundledPackages(): Plugin {
  return {
    name: 'bundled-packages',
    generateBundle(_options, bundle) {
      const packages = new Set<string>()
      for (const chunk of Object.values(bundle)) {
        if (chunk.type !== 'chunk')
          continue
        for (const [id, module] of Object.entries(chunk.modules)) {
          const i = id.lastIndexOf('/node_modules/') + '/node_modules/'.length
          if (i < '/node_modules/'.length || module.renderedLength === 0)
            continue
          const [scope, name] = id.slice(i).split('/')
          packages.add(id.slice(id.indexOf('/node_modules/') + 1, i) + (scope.startsWith('@') ? scope + '/' + name : scope))
        }
      }
      this.emitFile({ type: 'asset', fileName: 'bundled-packages.json', source: JSON.stringify([...packages].sort(), null, 1) + '\n' })
    }
  }
}

// `npm start` serves the page only; the REST API is the broker's. Every request outside /frontend is
// passed on to the broker named by JFJOCH_BROKER (default: the local one of docs/JFJOCH_BROKER.md).
const broker = process.env.JFJOCH_BROKER ?? 'http://localhost:5232'

// https://vitejs.dev/config/
export default defineConfig({
  base: '/frontend/',
  plugins: [react(), bundledPackages()],
  server: {
    proxy: {
      '^/(?!frontend(/|$)).+': { target: broker, changeOrigin: true }
    }
  }
})
