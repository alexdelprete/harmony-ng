/** An IPv4 address or a host name (a fully qualified one may end in a dot): what install_hub.py's
 *  --hub-ip takes. No IPv6 literal: the tools build user@host and http://host/ strings without brackets. */
const LABEL = '[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?';
const ADDRESS = new RegExp(`^${LABEL}(?:\\.${LABEL})*\\.?$`);

export function isAddress(text: string): boolean {
  return text.replace(/\.$/, '').length <= 253 && ADDRESS.test(text);
}
