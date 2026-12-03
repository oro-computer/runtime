import { config } from 'oro:application'

const source = config.device_check_external_url
if (source) {
  let url
  try { url = new URL(source) } catch {}
  if (url && ['http:', 'https:'].includes(url.protocol) && url.origin !== window.origin) {
    const frame = document.getElementById('external').content.querySelector('iframe')
    frame.src = url.href
    document.body.append(frame)
  } else {
    const error = document.createElement('p')
    error.setAttribute('role', 'alert')
    error.textContent = 'Set device_check.external_url to an HTTP or HTTPS URL on a different origin.'
    document.body.append(error)
  }
}
