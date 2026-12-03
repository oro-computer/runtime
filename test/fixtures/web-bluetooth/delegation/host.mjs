import { spawn } from 'node:child_process'
import { once } from 'node:events'
import { cp, mkdtemp, readFile, writeFile } from 'node:fs/promises'
import { createServer } from 'node:http'
import { tmpdir } from 'node:os'
import path from 'node:path'
import { parse, stringify } from '../../../../api/toml.js'

const server = createServer((request, response) => {
  if (request.url !== '/') {
    response.writeHead(404).end()
    return
  }
  response.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Permissions-Policy': 'bluetooth=()' })
  response.end(`<!doctype html><html lang="en"><meta charset="utf-8">
    <title>External content</title>
    <h1>External content</h1><p id="status" role="status"></p>
    <script type="module">
      const status = document.querySelector('#status')
      if (!navigator.bluetooth) {
        status.textContent = 'Bluetooth unavailable in this frame'
      } else {
        try {
          await navigator.bluetooth.getDevices()
          status.textContent = 'Unexpected Bluetooth access'
        } catch (error) {
          status.textContent = 'Bluetooth enumeration returned ' + error.name
        }
      }
    </script></html>`)
})

try {
  server.listen(0, '127.0.0.1')
  await once(server, 'listening')
  const origin = 'http://127.0.0.1:' + server.address().port
  const directory = await mkdtemp(path.join(tmpdir(), 'oro-bluetooth-host-'))
  await cp(new URL('../app/', import.meta.url), path.join(directory, 'app'), { recursive: true })
  const config = parse(await readFile(new URL('../oro.toml', import.meta.url), 'utf8'))
  config.device_check ??= {}
  config.device_check.external_url = origin + '/'
  config.webview ??= {}
  config.webview.navigator ??= {}
  config.webview.navigator.policies_allowed = origin + '/*'
  await writeFile(path.join(directory, 'oro.toml'), stringify(config))
  const child = spawn(process.env.OROC || 'oroc', ['build', '--run', directory], { stdio: 'inherit' })
  const [code] = await once(child, 'exit')
  process.exitCode = code ?? 1
} finally {
  server.close()
}
