// Usage: node tests/test_admin_page.mjs [path/to/index.html]
// Runs the admin page's own script (no browser) on SMS with hostile sender names and
// texts, renders the SMS list, then runs every inline handler (onclick=...) the way a
// browser does: HTML-decode the attribute, then run it as JavaScript. Passes only if
// each handler hands the exact original value to compose()/copyText()/thread, nothing
// else runs, and no tag from the data appears in the page.
import fs from 'node:fs';
import vm from 'node:vm';

const file = process.argv[2] || new URL('../firmware/main/www/index.html', import.meta.url);
const html = fs.readFileSync(file, 'utf8');
const script = html.slice(html.indexOf('<script>') + 8, html.lastIndexOf('</script>'));

const els = new Map();
const el = id => {
  if (!els.has(id)) els.set(id, { id, value: '', innerHTML: '', textContent: '', className: '', style: {},
    classList: { add() {}, remove() {}, toggle() {} }, addEventListener() {}, focus() {}, scrollIntoView() {} });
  return els.get(id);
};
const page = vm.createContext({
  document: { getElementById: el, querySelectorAll: () => [], body: el('body') },
  window: { addEventListener() {} }, location: { hash: '' }, navigator: {},
  fetch: () => new Promise(() => {}), setInterval() {}, setTimeout() {}, console,
});
vm.runInContext(script, page);

const evil = [
  "a'+pwned()+'",                // ends the old '...' string
  "McDonald's",                  // an ordinary name that broke the Reply button
  '"><img src=x onerror=pwned()>',
  "x\\';pwned();//",             // backslash before the quote
  "</script><b>x</b>",
  'Bank line',              // line separator: legal in JSON, once broke JS strings
];
const inbox = evil.map((s, i) => ({ id: i + 1, from: s, text: 'text ' + s, rx: 1700000000 + i, parts: 1, otp: false }));
vm.runInContext('inbox=' + JSON.stringify(inbox) + ';outbox=[];seen=0;thread=null;', page);

const decode = s => s.replace(/&(amp|lt|gt|quot|#39);/g, (_, e) => ({ amp: '&', lt: '<', gt: '>', quot: '"', '#39': "'" }[e]));
let fail = 0;
const check = (ok, what) => { console.log((ok ? 'ok   ' : 'FAIL ') + what); if (!ok) fail++; };

function handlers(markup) {
  const out = [];
  for (const m of markup.matchAll(/\son[a-z]+="([^"]*)"/g)) out.push(decode(m[1]));
  return out;
}
function run(code) {
  const calls = [];
  const rec = name => (...a) => calls.push([name, ...a]);
  const ctx = vm.createContext({ compose: rec('compose'), copyText: rec('copyText'), fwdSms: rec('fwdSms'),
    delOne: rec('delOne'), sel: rec('sel'), renderSms: rec('renderSms'), pwned: rec('PWNED'), alert: rec('PWNED'),
    thread: undefined, this: {} });
  try { vm.runInContext(code, ctx); } catch (e) { calls.push(['THREW', String(e)]); }
  return { calls, thread: ctx.thread };
}

// 1. Conversation list: each sender is its own conversation; clicking opens exactly it.
vm.runInContext('$("sms_f").value="all";renderSms()', page);
let list = el('smslist').innerHTML;
check(!/<img|<b>x<\/b>|<\/script>/.test(list), 'conversation list: no tag from the data in the page');
const opened = handlers(list).map(run);
check(opened.every(r => !r.calls.some(c => c[0] == 'PWNED' || c[0] == 'THREW')), 'conversation list: handlers run only the page\'s own code');
const keys = opened.map(r => r.thread).sort();
check(JSON.stringify(keys) == JSON.stringify(evil.map(s => s.trim()).sort()), 'conversation list: one conversation per sender name, opened by its exact name');

// 2. Each bubble's Reply hands over the exact sender; Copy the exact text.
vm.runInContext('thread=null;$("sms_q").value="";$("sms_f").value="unread";renderSms()', page);
list = el('smslist').innerHTML;
check(!/<img|<b>x<\/b>|<\/script>/.test(list), 'bubbles: no tag from the data in the page');
const calls = handlers(list).flatMap(h => run(h).calls);
check(!calls.some(c => c[0] == 'PWNED' || c[0] == 'THREW'), 'bubbles: handlers run only the page\'s own code');
const replies = calls.filter(c => c[0] == 'compose').map(c => c[1]).sort();
check(JSON.stringify(replies) == JSON.stringify([...evil].sort()), 'bubbles: Reply gets the exact sender');
const copies = calls.filter(c => c[0] == 'copyText').map(c => c[1]);
check(evil.every(s => copies.includes('text ' + s)), 'bubbles: Copy gets the exact text');

console.log(fail ? fail + ' failure(s)' : 'admin page: all passed');
process.exit(fail ? 1 : 0);
