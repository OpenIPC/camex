//
// Copyright (c) OpenIPC  https://openipc.org  MIT License
//
// connect-test.js — docs/connect/index.html in jsdom (#146): the button's
// intent URL, the table, the desktop command. Run by
// docker/test-connect-page.sh.
//
'use strict';
const fs = require('fs');
const { JSDOM, VirtualConsole } = require('jsdom');

const page = fs.readFileSync('index.html', 'utf8');
let fails = 0;
const check = (ok, what) => { console.log((ok ? 'ok: ' : 'FAIL: ') + what); if (!ok) fails++; };
const open = (hash) => new JSDOM(page, {
    url: 'https://openipc.github.io/camex/connect/' + hash, runScripts: 'dangerously',
    virtualConsole: new VirtualConsole(),
}).window.document;

const KEY = '+v/tp4H5gAJTw3y6yaU1zbS6a6fUDV+e5EI6oh7cTZk=';
const hash = '#h=vpn.example.org&p=5900&t=tcp&k=' + KEY + "&s=it's%20%26%20%2B";
let d = open(hash);
const btn = d.getElementById('open').getAttribute('href');
const enc = "h=vpn.example.org&p=5900&t=tcp&k=" + encodeURIComponent(KEY) + "&s=it's%20%26%20%2B";
check(btn === 'intent://connect?' + enc + '#Intent;scheme=camex;package=org.openipc.camex;' +
      'S.browser_fallback_url=https%3A%2F%2Fgithub.com%2FOpenIPC%2Fcamex%2Freleases%2Flatest%2Fdownload%2Fcamex-android.apk;end',
      'the button: the checked fields %XX-encoded, for camex://connect of the app');
const cells = [].map.call(d.querySelectorAll('#fields td'), (td) => td.textContent);
check(cells.join('|') === 'Server host|vpn.example.org|Port|5900|Transport|tcp|Server public key|' + KEY,
      'the table: host, port, transport, key; not the psk');
check(!d.getElementById('ok').hidden && d.getElementById('bad').hidden, 'the settings are shown');
check(d.getElementById('cli').textContent === "camex --mode client --auto --server-host 'vpn.example.org' " +
      "--port '5900' --transport tcp --server-pubkey '" + KEY + "' --psk '<psk>'",
      'the desktop command shown: the psk left out');
check(d.getElementById('cli-psk').textContent === "camex --mode client --auto --server-host 'vpn.example.org' " +
      "--port '5900' --transport tcp --server-pubkey '" + KEY + "' --psk 'it'\\''s & +'",
      'the command with the psk (behind "details"): decoded and quoted for the shell');
// A repeated field: the last one wins, as in the app
d = open('#h=x&p=1x&p=5900&k=' + KEY + '&s=y');
check(!d.getElementById('ok').hidden && /Port5900Server/.test(d.getElementById('fields').textContent) &&
      !/1x/.test(d.getElementById('open').getAttribute('href')),
      'a repeated field: the last one, the link not refused for the first');
// Many repeated fields: one pass, not one scan per field
const many = '#h=x&k=' + KEY + '&s=y&' + Array(50001).join('x=1&') + 'p=5800';
const t0 = Date.now(); d = open(many);
check(!d.getElementById('ok').hidden && Date.now() - t0 < 5000, '50000 repeated fields: read at once');
d = open('#h=x&k=' + KEY + '&s=y&n=cam%401');
check(!d.getElementById('ok').hidden && /--name 'cam@1'/.test(d.getElementById('cli-psk').textContent),
      'a client name with @: taken, as camex takes it');
// "#Intent;" in the psk stays inside the query
d = open('#h=x&k=' + KEY + '&s=a%23Intent%3Bscheme%3Dhttp%3Bend');
const b2 = d.getElementById('open').getAttribute('href');
check(b2.split('#Intent;').length === 2 && b2.indexOf('s=a%23Intent%3Bscheme%3Dhttp%3Bend#Intent;') > 0,
      'a psk with #Intent; cannot end the intent\'s query');
d = open('#h=x&k=' + KEY + '&s=y&m=1400&a=0&n=cam-1');
check(d.getElementById('cli-psk').textContent === "camex --mode client --auto --name 'cam-1' --server-host 'x' " +
      "--port '5800' --mtu 1400 --keepalive 0 --server-pubkey '" + KEY + "' --psk 'y'",
      'the desktop command has the name, MTU and keepalive of the link');
check(open(hash).getElementById('cli-defaults').hidden, 'a link with port and transport: no note on defaults');
d = open('#h=x&k=' + KEY + '&s=y');
check(!d.getElementById('cli-defaults').hidden &&
      /no port and no transport: the command uses port 5800 \(this page's\) and UDP \(camex's default\)/.test(d.getElementById('cli-defaults').textContent),
      'a link without port and transport: the command says it uses camex\'s defaults');
d = open('#h=x&k=' + KEY + '&s=y&m=1');
check(d.getElementById('ok').hidden && /malformed: MTU/.test(d.getElementById('malformed').textContent),
      'an MTU out of range: named as malformed, not shown as ready');
d = open('#h=x&k=AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA%3D&s=hex%3Abad');
check(d.getElementById('ok').hidden &&
      /Server public key, Pre-shared key/.test(d.getElementById('malformed').textContent),
      'an all-zero key and a bad hex: psk: named as malformed');
d = open('#h=x&k=' + KEY + '&s=%C2%A0nbsp%C2%A0');
check(!d.getElementById('ok').hidden, 'a psk with U+00A0 at its ends: taken, as the app takes it');
d = open('#h=x&k=' + KEY + '&s=%20lead');
check(d.getElementById('ok').hidden, 'a psk with a blank at its start: malformed');
d = open('#h=x&p=5800');
check(d.getElementById('ok').hidden && !d.getElementById('bad').hidden, 'no key or psk: "no camex settings"');
d = open('#h=x&k=' + KEY + '&s=%E0%A4');
check(d.getElementById('ok').hidden && /malformed: Pre-shared key/.test(d.getElementById('malformed').textContent),
      'a malformed escape: that field named as malformed');
d = open('#h=vpn.example.org&w=field%20cameras&e=north');
check(!d.getElementById('ok').hidden && /Network selectornorth/.test(d.getElementById('fields').textContent) &&
      !/field cameras/.test(d.getElementById('fields').textContent) &&
      /w=field%20cameras&e=north/.test(d.getElementById('open').getAttribute('href')),
      'a network and its selector (w=, e=): ready, the selector shown, the name not, both passed on to the app');
check(d.getElementById('cli').textContent === "camex --mode client --auto --server-host 'vpn.example.org' " +
      "--port '5800' --network '<network>' --network-selector 'north'" &&
      d.getElementById('cli-psk').textContent === "camex --mode client --auto --server-host 'vpn.example.org' " +
      "--port '5800' --network 'field cameras' --network-selector 'north'",
      'the commands with --network and --network-selector, the name only in the one behind "details"');
d = open('#h=x&k=' + KEY + '&s=y&w=cams&e=north');
check(d.getElementById('ok').hidden && /Network selector \(only with a network name and without a psk\)/.test(d.getElementById('malformed').textContent),
      'a selector with a psk: refused, as the app refuses it');
d = open('#h=x&w=cams&e=a%20b');
check(d.getElementById('ok').hidden && /malformed: Network selector/.test(d.getElementById('malformed').textContent),
      'a selector with a space: named as malformed');
d = open('#h=x&k=' + KEY + '&s=y&o=5555%2C2222');
check(!d.getElementById('ok').hidden && /Open ports \(Android\)5555,2222/.test(d.getElementById('fields').textContent) &&
      /o=5555%2C2222/.test(d.getElementById('open').getAttribute('href')) &&
      !/5555/.test(d.getElementById('cli-psk').textContent),
      'open ports (o=, #225): ready, shown, passed on to the app, not in the desktop command');
d = open('#h=x&k=' + KEY + '&s=y&o=');
check(!d.getElementById('ok').hidden, 'an empty o= (all closed): ready');
d = open('#h=x&k=' + KEY + '&s=y&o=5555%C2%A02222');
check(d.getElementById('ok').hidden && /malformed: Open ports/.test(d.getElementById('malformed').textContent),
      'open ports split by U+00A0: malformed, as the app refuses them');
d = open('#h=x&k=' + KEY + '&s=y&o=5555%2C70000');
check(d.getElementById('ok').hidden && /malformed: Open ports \(Android\)/.test(d.getElementById('malformed').textContent),
      'an open port out of range: named as malformed');
check(!/<script[^>]+src=|<link[^>]+href=|<img|fetch\(|XMLHttpRequest/.test(page),
      'the page loads nothing from anywhere');
process.exit(fails ? 1 : 0);
