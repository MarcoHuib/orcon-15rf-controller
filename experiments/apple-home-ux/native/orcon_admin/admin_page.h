#pragma once
// The management boot's page: the owner key login, HomeKit pairing (QR and code), pairings, reset, exit.
// Script in its own file so the Content-Security-Policy needs no inline script.
namespace admin_https {
namespace assets {
constexpr char html[] = R"HTML(<!doctype html>
<html lang="nl"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Orcon beheer</title>
<style>body{font:16px system-ui,sans-serif;margin:1rem auto;max-width:40rem;padding:0 1rem}label{display:block;margin:.5rem 0}
#qr img{width:14rem;height:14rem}#code{font-size:1.6rem;letter-spacing:.1rem}li{margin:.3rem 0}</style>
<h1>Orcon beheer</h1>
<p id="left" role="status">Laden…</p>
<section id="login" hidden><h2>Aanmelden met je eigenaarssleutel</h2>
<p>Kies het sleutelbestand dat je bij de installatie hebt bewaard en vul de wachtwoordzin in. Het controleren duurt enkele seconden.</p>
<form id="login-form"><label>Sleutelbestand <input id="keyfile" type="file" accept=".pem,.txt" required></label>
<label>Wachtwoordzin <input id="passphrase" type="password" autocomplete="off" required></label>
<button>Aanmelden</button></form></section>
<section id="admin" hidden><h2>Apple HomeKit</h2><p id="hap"></p>
<button id="setup" hidden>HomeKit activeren</button>
<button id="open">Koppelvenster openen</button> <button id="close">Koppelvenster sluiten</button>
<div id="pairing" hidden><p>Scan de code met de Woning-app of typ de cijfers in. Het venster sluit vanzelf na <span id="seconds"></span> seconden.</p>
<div id="qr"></div><p id="code"></p></div>
<h3>Koppelingen</h3><ul id="controllers"></ul>
<button id="reset">HomeKit op dit apparaat wissen</button>
<h2>Klaar</h2><button id="exit">Terug naar normaal gebruik</button></section>
<details><summary>Vertrouwen in dit apparaat</summary>
<p>Vingerafdruk (SHA-256) van de apparaat-root, te vergelijken met wat je systeem bij het certificaat toont:</p>
<p id="root"></p>
<p>Na eigendomsoverdracht of vernieuwen kun je een oude Orcon-root verwijderen. Die kan niets anders bevestigen,
omdat de sleutel ervan na het maken van het servercertificaat niet meer bestaat.</p>
<ul><li>iPhone en iPad: Instellingen › Algemeen › VPN en apparaatbeheer</li>
<li>Mac: Sleutelhangertoegang › Systeem › Certificaten</li>
<li>Android: Instellingen › Beveiliging › Versleuteling en inloggegevens › Gebruikersgegevens</li>
<li>Windows: certmgr.msc › Vertrouwde basiscertificeringsinstanties</li></ul></details>
<p id="message" role="alert"></p>
<script src="/app.js"></script></html>
)HTML";

constexpr char js[] = R"JS("use strict";
let token = "";
const $ = id => document.getElementById(id);
async function call(path, body) {
  const options = body === undefined ? {} : { method: "POST", body: JSON.stringify(body),
    headers: { "Content-Type": "application/json", "X-Orcon-Token": token } };
  const response = await fetch(path, options);
  const data = await response.json().catch(() => ({}));
  if (!response.ok) throw new Error(data.error === "bad-key-or-passphrase" ? "Sleutelbestand of wachtwoordzin klopt niet."
    : data.error ?? `HTTP ${response.status}`);
  return data;
}
async function refresh() {
  const s = await call("/api/admin/state");
  $("left").textContent = `Tijdelijke beheermodus, nog ${Math.ceil(s.left_s / 60)} minuten. Matter staat zolang uit.`;
  $("root").textContent = s.root_sha256;
  $("login").hidden = s.login;
  $("admin").hidden = !s.login;
  if (!s.login) return;
  token = s.token;
  const h = s.hap;
  $("hap").textContent = `Status: ${h.state}. ${h.paired} koppeling(en). Koppelvenster ${h.window === "open" ? "open" : "dicht"}.`;
  $("setup").hidden = h.state !== "setup-required";
  if (h.window !== "open") $("pairing").hidden = true;
  $("controllers").replaceChildren(...h.controllers.map(c => {
    const item = document.createElement("li"), button = document.createElement("button");
    item.textContent = `${c.id.slice(0, 8)}… ${c.admin ? "(beheerder) " : ""}`;
    button.textContent = "Intrekken";
    button.onclick = () => confirm("Deze koppeling intrekken?") &&
      act(() => call("/api/admin/homekit/remove", { id: c.id }), "Koppeling ingetrokken.");
    item.append(button);
    return item;
  }));
}
async function act(run, done) {
  try { await run(); $("message").textContent = done; }
  catch (error) { $("message").textContent = error.message; }
  refresh().catch(() => {});
}
$("login-form").onsubmit = event => {
  event.preventDefault();
  $("message").textContent = "Sleutel controleren…";
  act(async () => {
    const pem = await $("keyfile").files[0].text();
    const reply = await call("/api/admin/login", { pem, passphrase: $("passphrase").value });
    token = reply.token;
    $("passphrase").value = "";
  }, "Aangemeld.");
};
$("setup").onclick = () => act(() => call("/api/admin/homekit/setup", {}), "HomeKit is op dit apparaat voorbereid.");
$("open").onclick = () => act(async () => {
  const w = await call("/api/admin/homekit/window", { open: true });
  $("code").textContent = w.code;
  const image = new Image();
  image.alt = `QR-code ${w.payload}`;
  image.src = "data:image/svg+xml;base64," + btoa(w.qr);
  $("qr").replaceChildren(image);
  $("seconds").textContent = w.seconds;
  $("pairing").hidden = false;
}, "Koppelvenster open.");
$("close").onclick = () => act(async () => {
  await call("/api/admin/homekit/window", { open: false });
  $("pairing").hidden = true;
}, "Koppelvenster gesloten.");
$("reset").onclick = () => confirm("Alle HomeKit-koppelingen en -namen op dit apparaat wissen? De controller herstart.") &&
  act(() => call("/api/admin/homekit/reset", { confirm: "HomeKit" }), "De controller herstart en wist HomeKit.");
$("exit").onclick = () => act(() => call("/api/admin/exit", {}), "De controller herstart in normaal gebruik.");
refresh().catch(error => { $("message").textContent = error.message; });
setInterval(() => refresh().catch(() => {}), 10000);
)JS";
}
}
