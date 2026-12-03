import assert from 'node:assert/strict'
import { spawn } from 'node:child_process'
import { once } from 'node:events'
import { copyFile, mkdir, mkdtemp, readFile, writeFile } from 'node:fs/promises'
import { createServer } from 'node:http'
import { tmpdir } from 'node:os'
import path from 'node:path'

const mode = process.argv[2] ?? 'oro'
assert.ok(['oro', 'chromium', 'chromium-stock'].includes(mode), 'Use oro, chromium or chromium-stock')
const frames = new URL('./frames.js', import.meta.url)
const source = await readFile(frames)
const html = script => '<!doctype html><meta charset="utf-8"><script type="module">' + script + '</script>'
const servers = []
const origins = []

async function listen () {
  let changingResponseLoads = 0
  const server = createServer((req, res) => {
    const url = new URL(req.url, 'http://127.0.0.1')
    res.setHeader('Cache-Control', 'no-store')
    if (url.pathname === '/frames.js') {
      res.setHeader('Content-Type', 'text/javascript')
      return res.end(source)
    }
    if (url.pathname === '/redirect') {
      res.writeHead(302, { Location: origins[1] + '/child' + url.search })
      return res.end()
    }
    res.setHeader('Content-Type', 'text/html; charset=utf-8')
    let policy = url.searchParams.get('policy')
    if (url.pathname === '/changing-policy' && ++changingResponseLoads > 1) policy = 'deny'
    if (policy === 'deny') res.setHeader('Permissions-Policy', 'bluetooth=()')
    if (policy === 'self') res.setHeader('Permissions-Policy', 'bluetooth=(self)')
    if (policy === 'report-only') res.setHeader('Permissions-Policy-Report-Only', 'bluetooth=()')
    if (url.pathname === '/child' || url.pathname === '/changing-policy') {
      return res.end(html("import { reportFrame } from './frames.js'; await reportFrame(" + JSON.stringify(origins[0]) + ')'))
    }
    if (url.pathname === '/') return res.end('<!doctype html><title>Bluetooth policy check</title>')
    res.writeHead(404)
    res.end()
  })
  servers.push(server)
  server.listen(0, '127.0.0.1')
  await once(server, 'listening')
  origins.push('http://127.0.0.1:' + server.address().port)
}

async function chromium () {
  const { default: puppeteer } = await import('puppeteer')
  const browser = await puppeteer.launch({
    executablePath: process.env.PUPPETEER_EXECUTABLE_PATH,
    args: mode === 'chromium'
      ? ['--enable-features=WebBluetooth,WebBluetoothNewPermissionsBackend', '--enable-blink-features=WebBluetooth,WebBluetoothGetDevices']
      : []
  })
  try {
    console.log(`${await browser.version()} (${mode === 'chromium' ? 'Web Bluetooth reference flags enabled' : 'default Web Bluetooth settings'})`)
    const page = await browser.newPage()
    await page.goto(origins[0])
    return await page.evaluate(async origins => {
      const { probeBluetooth, runDelegationCases } = await import('./frames.js')
      const parent = await probeBluetooth()
      return { parent, cases: parent === 'allowed' ? await runDelegationCases(...origins) : [] }
    }, origins)
  } finally {
    await browser.close()
  }
}

async function oro () {
  const directory = await mkdtemp(path.join(tmpdir(), 'oro-bluetooth-delegation-'))
  const app = path.join(directory, 'app')
  const output = path.join(directory, 'results.json')
  const policy = 'bluetooth=(self "' + origins.join('" "') + '")'
  await mkdir(app)
  await copyFile(frames, path.join(app, 'frames.js'))
  await writeFile(path.join(directory, 'oro.toml'), `[build]
name = "bluetooth-delegation"
copy = "app"
[meta]
bundle_identifier = "oro.qualification.bluetoothdelegation"
version = "1.0.0"
[window]
index = "index.html"
[permissions]
allow_bluetooth = true
[webview]
headers = 'Permissions-Policy: ${policy}'
[webview.navigator]
policies_allowed = "${origins.map(origin => origin + '/*').join(' ')}"
`)
  await writeFile(path.join(app, 'index.html'), '<!doctype html><script type="module" src="run.js"></script>')
  await writeFile(path.join(app, 'run.js'), `import { probeBluetooth, runDelegationCases } from './frames.js'
import fs from 'oro:fs/promises'
import { exit } from 'oro:application'
import { bluetoothContainerAllowsOrigin } from 'oro:internal/bluetooth-document'
let report
try {
  for (let i = 0; i < 200 && !navigator.bluetooth; ++i) await new Promise(resolve => setTimeout(resolve, 25))
  const resource = await fetch('./frames.js')
  report = { packagedPolicy: resource.headers.get('Permissions-Policy'), parent: await probeBluetooth(), cases: await runDelegationCases(...${JSON.stringify(origins)}, bluetoothContainerAllowsOrigin) }
} catch (error) {
  report = { error: String(error) }
}
await fs.writeFile(${JSON.stringify(output)}, JSON.stringify(report))
await exit()
`)
  const child = spawn(process.env.OROC || 'oroc', ['build', '--run', directory], { stdio: 'inherit' })
  const [code] = await once(child, 'exit')
  assert.equal(code, 0, 'Oro app did not finish')
  const report = JSON.parse(await readFile(output, 'utf8'))
  if (!report.error) {
    assert.equal(report.packagedPolicy, policy, 'Packaged resource must return both complete origins in Permissions-Policy')
    console.log('PASS packaged response preserves both policy origins and ports')
  }
  return report
}

try {
  await listen()
  await listen()
  const report = mode === 'oro' ? await oro() : await chromium()
  assert.equal(report.parent, 'allowed', report.error || `Top-level Bluetooth reported "${report.parent}". Iframe qualification requires a working getDevices().`)
  assert.ok(report.cases.some(test => test.expected) && report.cases.some(test => !test.expected))
  let missing = 0
  for (const { name, expected, actual, container, expectedContainer } of report.cases) {
    if (mode === 'oro') assert.equal(container, expectedContainer, name + ' iframe allowlist')
    const denied = actual === 'SecurityError' || (mode === 'oro' && actual === 'unavailable')
    const passed = expected ? actual === 'allowed' : denied
    console.log(`${passed ? 'PASS' : 'FAIL'} ${name} — ${actual}`)
    if (!passed) missing++
  }
  if (mode === 'oro') console.log(`Matched all ${report.cases.length} outer iframe allowlist decisions`)
  if (missing) process.exitCode = 1
} finally {
  for (const server of servers) server.close()
}
