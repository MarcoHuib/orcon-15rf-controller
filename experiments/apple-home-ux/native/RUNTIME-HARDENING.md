# Combined: webtimeout, geheugen, duurtest en beveiligd beheer

> Vervolg: [RUNTIME-HARDENING-2.md](RUNTIME-HARDENING-2.md). Daarin zijn opgelost: de HAP-sessiereset (hoofdstuk 3 hieronder), M3 met behoud van de hostnaam, de beheerboot en het certificaatvertrouwen.

Deze fase werkt verder vanaf 9889395 en richt zich uitsluitend op de resterende blokkades uit [Combined-onderhoud, HomeKit-opslag en beveiliging](PRODUCTION-BLOCKERS.md). Alle metingen zijn virtueel: QEMU met OpenETH, de echte ESP-Matter-stack, de gepinde Espressif HAP-SDK (`3b1229f`, opnieuw gekloond en geverifieerd) en `hap-controller` 0.10.2 als testclient. Er is niets geïnstalleerd, ondertekend of naar een Heltec verstuurd. Bèta 2 en de productieconfiguratie in `idf/config` zijn ongewijzigd.

## 1. Oorzaak van de webtimeout

**Uitkomst: geen geheugen- of webserverprobleem, maar lwIP-TIME_WAIT op het apparaat in combinatie met hergebruik van een clientpoort.** Het mechanisme zit in de TCP-stack van het apparaat en geldt dus ook voor de echte Orcon-webserver. De Linux-bridge van de fixture maakt het alleen vaker zichtbaar.

### Reproductie

De ongewijzigde duurtestbelasting van 9889395 liep 15 minuten met uitsluitend observatie toegevoegd:

- tijd per deelopdracht;
- een bridgelog per verbinding met bronpoort en bytes;
- de lwIP-TCP-toestanden van het apparaat voor poort 8080;
- een directe aanvraag vanuit de container die Docker en de bridge overslaat.

Van de 644 cycli faalde er één, nummer 220:

| Deelopdracht in cyclus 220 | Resultaat |
| --- | --- |
| Webaanvraag | **timeout na 15.001 ms** |
| Nieuwe HAP-verbinding met Pair Verify en uitlezen | 218 ms |
| HAP-write van de tweede controller | 11 ms |
| Matter-write | 163 ms |

Direct na de timeout:

- **Apparaat:** 219 bediende aanvragen, dus de webserver heeft dit verzoek nooit gezien. Geen SYN_RCVD- of ESTABLISHED-verbinding op poort 8080, wel 12 TIME_WAIT-PCB's. De langste loopiteratie was 6 ms.
- **Herhaalpogingen:** een directe aanvraag vanuit de container slaagde in 9 ms, een nieuwe hostaanvraag in 13 ms.
- **Bridgelog:** verbinding 442 werd door de bridge geaccepteerd, maar de TCP-connect naar het apparaat voltooide pas na **67,1 s**. Ze gebruikte bronpoort 44278, dezelfde poort als verbinding 417 17,8 s eerder.

Van alle 646 bridgeverbindingen in de run was dit de enige bronpoort die binnen 120 s terugkwam.

### Mechanisme

De pakketopname van de deterministische proef hieronder toont op de TAP-link hetzelfde verloop. De opname bestond nog niet tijdens de duurtest; daar komt het bewijs uit de bridgelog en de lwIP-toestand.

1. De Arduino-WebServer antwoordt altijd met `Connection: close` en sluit zelf als eerste. Het apparaat houdt die 4-tuple daarna 2 × MSL = 120 s in TIME_WAIT.
2. Een nieuwe SYN op dezelfde 4-tuple krijgt van lwIP een kale ACK met de volgnummers van de oude verbinding. Linux beantwoordt die met een RST.
3. lwIP negeert de RST in TIME_WAIT. Het accepteert geen nieuwe SYN in TIME_WAIT (geen RFC 6191-hergebruik).
4. De client herhaalt de SYN met backoff. De verbinding wacht tot de TIME_WAIT-PCB verloopt of onder pooldruk wordt opgeruimd.

```
+0.021 8080>45906 AF   ← apparaat sluit als eerste
+1.023 45906>8080 S    ← nieuwe verbinding, zelfde bronpoort
+1.025 8080>45906 A    ← ACK van de oude verbinding
+1.025 45906>8080 R
+2.066 45906>8080 S    … herhaalt tot de client opgeeft
```

### Onderscheid naar laag

| Laag | Beoordeling |
| --- | --- |
| Geheugentekort | Uitgesloten. Heap tijdens de stall ±124 KB, geen allocatiefouten. |
| Socketuitputting | Uitgesloten. 6–7 BSD-sockets van de 16, de listener had geen achterstand. |
| HTTP-sessielimieten | Uitgesloten. De WebServer had geen openstaande client. |
| Taakprioriteiten en blokkerende bewerkingen | Uitgesloten. De loopiteratie duurde maximaal 6 ms en de andere protocollen liepen door. |
| Lockcontention en watchdog | Uitgesloten. Geen blokkade of reset, het apparaat bleef bemonsteren. |
| QEMU, bridge of Docker | Versterker, geen oorzaak. De Linux-bridge kiest bronpoorten per bestemming dicht bij elkaar. Hergebruik binnen 120 s kwam daardoor eens per ~640 verbindingen voor. |
| Testclient | Geen oorzaak. De `Connection: close`-header van de tweede run had geen effect, want de server sluit altijd zelf. |
| Echte Orcon-webserver | **Geraakt.** Dezelfde Arduino-WebServer en lwIP-standaarden. Een client die binnen 120 s een poort hergebruikt, wacht tot 120 s. Hoe vaak dat gebeurt, hangt af van het besturingssysteem van de client. |

### Deterministische proef

`test-combined.mjs timewait` doet een gewone aanvraag en bouwt daarna bewust een nieuwe verbinding op vanaf dezelfde bronpoort.

| Configuratie | Hergebruik na 1 s | Hergebruik na 6 s |
| --- | --- | --- |
| Ongewijzigd, `CONFIG_LWIP_TCP_MSL=60000` | **vastgelopen**, connect-timeout na 30 s | **vastgelopen**, connect-timeout na 30 s |
| `CONFIG_LWIP_TCP_MSL=2000` | verbonden na 4,1 s, antwoord 200 | verbonden na 1 ms, antwoord 200 |

### Oplossing

`native/web.defaults` zet uitsluitend voor de native onderzoeksbuilds en de fixture `CONFIG_LWIP_TCP_MSL=2000`, dus TIME_WAIT van 4 s. Op het lokale netwerk vangt dat elke herhaalde FIN nog ruim op. Een hergebruikte poort wacht nu hooguit circa 4 s in plaats van 120 s. Er komen ook minder PCB's in TIME_WAIT op de heap.

De Arduino-SDK, HTTP-timeouts, socketlimieten en TCP-buffers zijn niet aangepast. De `sdkconfig` van de fixture verschilt van 9889395 uitsluitend in deze MSL-waarde en de legacy-alias `CONFIG_TCP_MSL`. Voor productie is hetzelfde besluit nodig, met een fysieke meting.

### Vergelijkende duurtest

Beide runs gebruiken de ongewijzigde duurtestbelasting van 9889395 en dezelfde instrumentatie.

| Configuratie | Cycli | Webstalls | TIME_WAIT-PCB's in rust | Vrije heap in rust (mediaan) | Minimum sinds boot | Kleinste bemonsterde grootste blok |
| --- | ---: | ---: | --- | ---: | ---: | ---: |
| MSL 60.000 ms | 644 | 1 | 12–13 | 124.440 B | 105.328 B | 110.592 B |
| MSL 2.000 ms | 360¹ | 0 | 0–3 | 126.656 B | 105.280 B | 110.592 B |

¹ De run stopte na 360 cycli door een fout in de nieuwe testrunner: die las een half geschreven seriële regel. De runner wacht nu op complete regels. De 15- en 60-minutenproef in hoofdstuk 3 dragen de webtimeoutcontrole verder.

**Effect van de MSL-wijziging:**

- In rust is 2,2 KB meer heap vrij, omdat er minder PCB's in TIME_WAIT staan.
- Het minimum verschuift niet. De PCB-pool is begrensd op 16, en op piekmomenten neemt lwIP TIME_WAIT-PCB's al over voor nieuwe verbindingen.
- De stackwatermarks blijven binnen de spreiding van de basisrun.

**Beveiliging:** er verandert niets aan TLS, HAP, authenticatie of socketgrenzen. Een kortere TIME_WAIT verkleint alleen de bescherming tegen sterk vertraagde duplicaatsegmenten. Op een lokaal netwerk met een round-trip in milliseconden is 4 s daarvoor ruim voldoende.

## 2. Geheugenoptimalisatie

### Werkwijze

Elke wijziging is afzonderlijk gemeten. Alle varianten draaien op dezelfde fixture met de TIME_WAIT-fix, 300 s lang, met de duurtestbelasting van 9889395. Elke cyclus bevat:

- een nieuwe HAP-verbinding met Pair Verify;
- een HAP-write van een tweede controller;
- een Matter-write met actieve subscription;
- een webaanvraag.

Daarnaast lopen twee HAP-subscriptions en een Matter-subscription mee. Per run tellen deze waarden:

- **Vrij in rust:** de mediaan van de bemonsterde vrije interne heap na elke vijfde cyclus. Dit is de deterministische winst.
- **Minimum sinds boot:** het minimum van ESP-IDF, inclusief commissioning en Pair Setup. Dit is de screeningswaarde. Het minimum is een extreme waarde, met tussen runs ongeveer ±1–1,5 KB spreiding.

De screeningsgrens van 108.000 B is niet aangepast.

### Waar de piek vandaan komt

Een afzonderlijke meetbuild registreert bij elke allocatie welke taak het laagste punt bereikte (`qemu/attribution.defaults`, nooit in firmware). Tijdens de belasting ligt het diepste punt op het moment dat de Ethernet-ontvangsttaak een frame van 1.522 B alloceert. De laagste punten van de andere taken liggen binnen ongeveer 2 KB daarvan:

| Taak | Laagste punt | Allocatie op dat moment |
| --- | ---: | ---: |
| Ethernet-ontvangsttaak | 114.060 B | 1.522 B |
| CHIP | 115.456 B | pakketbuffer van 1.532 B |
| lwIP `tiT` | 115.576 B | — |
| HAP `httpd` | 115.588 B | — |
| Arduino-loop | 116.744 B | — |

De resterende dip van ongeveer 17 KB onder het rustniveau is dus gelijktijdige netwerkbuffering van Matter, HAP en web. Er is geen enkele grote verbruiker meer. Een "laagste punt" van 92 KB in de `main`-taak tijdens het opstarten is een meetartefact: ESP-IDF voegt na de start nog heapregio's toe.

### Resultaten

| Variant (300 s) | Vrij in rust | Winst in rust | Minimum sinds boot | Grootste blok | Kleinste vrije stack, gewijzigde taak | Fouten |
| --- | ---: | ---: | ---: | ---: | --- | ---: |
| 9889395, tweede duurtest (181 s) | — | — | 102.308 B | 102.400 B | HAP-HTTPD 6.056 B | 0 |
| Referentie A: alleen MSL-fix | 126.672 B | — | 106.820 B | 110.592 B | HAP-HTTPD 5.888 B; telemetrie 972 B | 0 |
| Referentie B: alleen MSL-fix | 126.800 B | — | 106.848 B | 110.592 B | HAP-HTTPD 6.084 B; telemetrie 1.180 B | 0 |
| M1: HAP-HTTPD-stack 12.288 → 9.216 B | 129.744 B | **+3.008 B** | 108.388 B | 110.592 B | HAP-HTTPD 2.816 B | 0 |
| M2: geen 20 ms-heapmonitor | 128.120 B | **+1.384 B** | 108.388 B | 110.592 B | telemetrie 572 B | 0 |
| M1 + M2, run A | 131.016 B | +4.280 B | **111.692 B** | 110.592 B | HAP-HTTPD 2.820 B; telemetrie 620 B | 0 |
| M1 + M2, run B | 131.036 B | +4.300 B | **110.696 B** | 110.592 B | HAP-HTTPD 2.820 B; telemetrie 572 B | 0 |
| M1 + M2 met attributiehooks | 130.852 B | +4.116 B | 113.148 B | 110.592 B | HAP-HTTPD 2.988 B; telemetrie 564 B | 0 |
| M1 + M2 + M3: één mDNS-responder, run A (alleen gemeten) | 135.708 B | +8.972 B | 116.108 B | 110.592 B | mDNS 1.628 B | 0 |
| M1 + M2 + M3, run B (alleen gemeten) | 135.540 B | +8.804 B | 116.904 B | 110.592 B | mDNS 1.964 B | 0 |

De winst in rust is de som van de afzonderlijke winsten. De overige stackwatermarks bleven binnen de spreiding van de referentie:

- Arduino-loop ≥ 1.352 B;
- CHIP ≥ 1.808 B;
- HAP-loop ≥ 1.920 B;
- mDNS ≥ 2.720 B;
- `tiT` ≥ 1.280 B.

Het grootste vrije blok bleef in elke sample 110.592 B; dat is de grootte van de grootste heapregio. Het hoogste aantal vrije blokken lag tussen 17 en 20 zonder oplopende trend. Fragmentatie nam binnen deze runs niet toe.

### Gevolgen per wijziging

| Wijziging | Functioneel | Beveiliging | Regressie |
| --- | --- | --- | --- |
| **M1** HAP-HTTPD-stack 9.216 B (`hap.defaults`) | Geen. Dezelfde SDK-paden. De piek van 6,4 KB omvat Pair Setup, het toevoegen en verwijderen van Pairings, herhaalde Pair Verify en het lezen van de accessoire-inventaris. De eerdere losse HAP-fixture gebruikte 6,9 KB. | Geen. Cryptografie en controles zijn ongewijzigd. | Duurtests, opslag, OTA en de volledige regressie in hoofdstuk 3. |
| **M2** heapmonitor uit in Combined (`memory.defaults`) | De 20 ms-bemonstering en de `[mem-low]`-, `[mem-phase]`- en `[mem-fail]`-regels vervallen. Die monitor is volgens zijn Kconfig bedoeld voor diagnostiekbuilds. De `[mem]`-regel, `GET /api/mem` en de owner-status met heap, minimum, grootste blok en stacks blijven. Ook de heapwalks van tot 29 ms vervallen. | Minder diagnostische oppervlakte, geen nieuwe. | Idem. |

### M3, één mDNS-responder: gemeten, niet overgenomen

Combined draait twee mDNS-responders op dezelfde UDP-poort 5353:

- de ESP-IDF-responder voor de Orcon-naam en voor HAP;
- de minimale responder van CHIP.

Met `SO_REUSE_RXTOALL` verwerken beide elk multicastpakket. `CONFIG_USE_MINIMAL_MDNS=n` (`qemu/variants/platform-mdns.defaults`) laat CHIP via de ESP-IDF-responder adverteren. Dat levert ongeveer 4,7 KB extra vrije heap in rust op en een minimum van 116,1–116,9 KB. Matter-commissioning en CASE werkten in QEMU.

De gepinde CHIP-code (`ESP32DnssdImpl.cpp`) zet bij elke publicatie echter met `mdns_hostname_set()` de hostnaam van de hele responder naar CHIP's MAC-naam. In de firmware lost `orcon15rf.local` dan niet meer op, en ook de geplande `orcon-<id>.local` uit hoofdstuk 5 niet. CHIP's subtype-registratie gaat ervan uit dat juist die naam de hoofdnaam is. De QEMU-proef kan dit niet zien, want die leest de Orcon-naam niet.

Een oplossing vraagt wrappers rond hostnaam, service- en subtype-registratie, plus een gedelegeerde MAC-hostnaam met adresbeheer bij DHCP-wissels. Of een afwijking van de MAC-afgeleide Matter-hostnaam ontstaan. Dat is een functioneel besluit met Matter-gevolgen. M3 is daarom niet in de definitieve configuratie opgenomen. Het is de meest renderende volgende stap als hoofdstuk 3 extra marge vraagt.

### Onderzocht en niet gewijzigd

| Onderdeel | Bevinding |
| --- | --- |
| HAP-HTTPD-sessiebuffers | Een beveiligde HAP-sessie kost ongeveer 120 B per verbinding. Acht open verbindingen zijn de HAP-norm voor IP-accessoires. Wijzigen levert weinig op en raakt compatibiliteit. |
| Matter-sessieconfiguratie | 8 exchange contexts en verkleinde eventbuffers zijn al ingesteld. Vijf fabrics is het Matter-minimum voor multi-admin. |
| mbedTLS | Dynamische buffers en vrijgave van configuratie en CA-certificaten waren al actief. |
| Netwerkbuffers (lwIP-venster, mailboxen) | Wel de resterende piek, maar netwerkconfiguratie met gevolgen voor doorvoer en OTA-download. Niet aangepast zonder afzonderlijk besluit. |
| Dubbele datastructuren en tijdelijke allocaties | De heapmonitor overlapte met de owner-status; dat is M2. In rust geen andere structurele verbruikers gevonden. |
| mDNS-stack (2,5 KB vrij) en HAP-loopstack (1,9 KB vrij) | Niet nodig voor de grens en te weinig marge voor wifi in de aanroepketen. Niet gewijzigd. |

**Uitkomst:** met M1 + M2 en de MSL-fix ligt het minimum sinds boot in de 300 s-belasting op 110,7–113,1 KB. Dat is 2,7–5,1 KB boven de screeningsgrens, waar 9889395 nog 5,7 KB tekortkwam. Het oordeel over langdurig gebruik volgt uit hoofdstuk 3.

## 3. Langdurige stabiliteit

### Belasting

`ORCON_SOAK_PROFILE=extended node qemu/test-combined.mjs soak` gebruikt de definitieve configuratie: MSL-fix, M1 en M2. Elke cyclus bevat:

- een nieuwe HAP-verbinding met Pair Verify en uitlezing;
- een HAP-write van de tweede controller;
- een Matter-write met afwisselende stand;
- een webaanvraag. Elke derde webaanvraag is de diagnostiekroute, die qua vorm en omvang overeenkomt met de owner-status.

Daarnaast lopen permanent twee HAP-subscriptions en een Matter-subscription. Periodiek komen daar bij:

- elke 40 cycli een Matter-herverbinding met een nieuw controllerproces, dus een nieuwe CASE-sessie en een nieuwe subscription;
- elke 40 cycli een herverbinding van de HAP-subscription;
- elke 60 cycli een derde HAP-controller. Een tweede beheerder voegt hem toe, hij leest de inventaris, wordt verwijderd en daarna geweigerd.

De runner registreert per cyclus:

- de duur per deelopdracht;
- elke fout, met daarbij de lwIP-toestand van het apparaat, een directe aanvraag die de bridge overslaat en een herhaalpoging;
- elke vijfde cyclus een geheugensample in rust;
- het verloop van vrije heap, minimum, grootste blok, vrije blokken, sockets en stacks.

### Resultaten

Alle runs gebruiken de definitieve configuratie: MSL-fix, M1 en M2.

| Run | Cycli | Mislukte cycli | Gebeurtenissen, allemaal geslaagd | Minimum sinds boot | Kleinste grootste blok | Vrij in rust (eerste → laatste vijfde) | Sockets max | Vrije blokken |
| --- | ---: | ---: | --- | ---: | ---: | --- | ---: | --- |
| 3 min, controle | 117 | 0 | 3 Matter, 2 HAP, 2 derde controller | 113.240 B | 110.592 B | 131.344 → 130.300 B | 8 | ≤ 17 |
| 15 min | 581 | 0 | 15 Matter, 14 HAP, 10 derde controller | 110.080 B | 110.592 B | 130.620 → 129.044 B | 11 | 17–22 |
| **60 min** | **2.330** | **0** | **58 Matter, 58 HAP, 39 derde controller** | **108.428 B** | 110.592 B | 129.192 → 128.992 B | 11 | 21–24 |
| 60 min, eerdere poging, na 11 min gestopt¹ | ~500 | 0 | idem | 106.992 B | 110.592 B | — | 11 | ≤ 22 |

¹ Deze poging is na 11 minuten gestopt om M3 te meten. De dip tot 106.992 B ontstond in een gewone cyclus zonder bijzondere gebeurtenis: een toevallige samenloop van netwerkbursts.

- **Webtimeouts en verbindingsfouten:** 0 in 3.028 cycli in de drie voltooide runs. Er waren geen herhaalpogingen na verwijderingen nodig.
- **Herstel:**
  - Matter-herverbinding met nieuwe CASE-sessie en subscription in hooguit 2,0 s;
  - HAP-herverbinding inclusief 2 s rustpauze in hooguit 2,2 s;
  - derde controller toevoegen, verifiëren, verwijderen en weigeren in hooguit 4,6 s, inclusief 2 × 2 s rustpauze.
- **Lekken:** in het uur daalde de vrije heap in rust lineair met 683 B per uur. Per kwartier lag de mediaan op 129.062, 129.000, 128.934 en 129.000 B. Dat is geen structureel lek.
- **Daling in de eerste minuten:** de daling van ongeveer 1,6 KB komt door HAP-verbindingen van geweigerde testcontrollers die `hap-controller` niet sluit, ongeveer 0,5 KB per stuk. Bij 11 sockets is de HAP-limiet van 8 verbindingen bereikt en ruimt de LRU van de HAP-server ze op. Hoofd- en gastcontroller bleven verbonden. Het minimum is gemeten met die limiet verzadigd.
- **Fragmentatie:** het grootste blok bleef 110.592 B en het aantal vrije blokken liep niet op.
- **Stacks:** de minima bleven op het niveau van de 300 s-runs:
  - Arduino-loop ≥ 1.360 B;
  - CHIP ≥ 1.952 B;
  - HAP-HTTPD ≥ 2.820 B;
  - HAP-loop ≥ 1.928 B;
  - mDNS ≥ 2.788 B;
  - `tiT` ≥ 1.280 B;
  - telemetrie ≥ 572 B.

  Uitzondering: de FreeRTOS-timertaak (`Tmr Svc`, 2.048 B, ongewijzigd) daalde in de laatste minuut van het uur eenmalig van 1.496 naar 552 B vrij. Dat gebeurde in een gewone cyclus. De HAP-SDK en Orcon gebruiken daar geen FreeRTOS-timers, dus de callback komt uit een andere IDF- of CHIP-component. Dit is een bestaand risico en hoort bij de fysieke validatie, eventueel met een ruimere timerstack.

**Oordeel:** de screeningsgrens van 108.000 B wordt gehaald in de voltooide 3-, 15- en 60-minutenruns. Er zijn geen fouten, lekken of fragmentatiegroei. De marge is in het uur echter maar 428 B, en een gestopte poging kwam eenmalig 1.008 B onder de grens. Normaal gebruik is daarmee **voorwaardelijk GO virtueel**: de grens wordt gehaald, maar niet met de gewenste extra marge. M3 levert gemeten 4,7 KB extra, maar vraagt eerst een hostnaambesluit (hoofdstuk 2). De QEMU-ontvangstdriver reserveert 1.522 B per frame, ook voor een ACK van 60 B. Dat drukt de piek in deze fixture omlaag; voor wifi is dat niet aangetoond.

### Bevinding: reset na verwijderen van een HAP-koppeling

Na het verwijderen van een koppeling sluit de gepinde SDK de sessies van die controller met `httpd_sess_trigger_close(server, fd)` (`esp_hap_pair_verify.c`). Die sluiting gebeurt later, in de HTTPD-taak. Sluit de client zelf eerder en krijgt een nieuwe verbinding hetzelfde socketnummer, dan treft de sluiting die nieuwe verbinding. De pakketopname toont dat het apparaat de verbinding accepteert, de Pair Verify-aanvraag ontvangt en 8 ms later een RST stuurt.

| Gerichte run, verwijdering elke 10 cycli | Verwijderingen | Getroffen nieuwe verbindingen | HAP-verbindingen open aan het eind |
| --- | ---: | --- | ---: |
| Beheerder met verwijderde koppeling hergebruikt (`hap-controller`-gedrag, zie onder) | 5 | 4× RST binnen 9 ms | 5 |
| Aparte korte beheerdersclient | 6 | elke verwijdering 1–2 mislukte nieuwe verbindingen | 7 |
| Idem, nieuwe verbinding pas 2 s na de verwijdering | 11 | 0 | normaal |

Zonder verwijderingen trad dit in duizenden nieuwe verbindingen niet op. De gevolgen:

- Eén mislukte nieuwe verbinding per verwijdering. Een controller die opnieuw verbindt, slaagt.
- Het apparaat bleef bereikbaar, de overige controllers bleven verbonden en Matter en web liepen door.
- De oplopende open HAP-verbindingen in de tweede run zijn mislukte testclients die hun socket niet sluiten. Een echte controller sluit zo'n verbinding. Wel geldt: elke open verbinding kost ongeveer 0,5 KB heap. De HTTPD van HAP ruimt bij 8 sockets via LRU op.
- De eigen adapter sluit bij het sluiten van het koppelvenster een Pair Setup-socket op dezelfde manier op nummer (`closePairWindow`). Daarvoor geldt hetzelfde theoretische risico.

**Oplossingsrichting, niet uitgevoerd:** sluit een socket alleen als bij uitvoering nog dezelfde sessie op dat nummer staat, met een generatieteller in plaats van een pointervergelijking. Doe dit voor de SDK-aanroep via een linker-wrap en voor `closePairWindow`. Dit is een productiepunt. De fixture-test en de runner wachten nu 2 s na een verwijdering, zoals een rustige controller. De gerichte proef blijft reproduceerbaar met `ORCON_SOAK_VISITOR_EVERY=10`.

### Bevindingen in de testclient en runner

- **Half gelezen regels.** De runner las de seriële log terwijl het apparaat nog schreef. Hij wacht nu op complete regels.
- **`removePairing()` in `hap-controller` 0.10.2** sluit de vaste verbinding met geweld maar houdt haar als standaard aan. De volgende aanvraag stuurt versleutelde frames met oude sleutels over een nieuwe TCP-verbinding. Het apparaat weigert die terecht met `400` of RST, waarna de client zonder timeout blijft wachten. Toevoegen en verwijderen gaan nu via een aparte, kortlevende beheerdersclient.
- **Resets midden in een aanvraag** komen in `hap-controller` niet als fout naar boven. Alle HAP-stappen in de duurproef hebben nu een deadline en worden met diagnose geregistreerd in plaats van te blokkeren.

## 4. OTA-onderhoudsmodus: regressie na de optimalisaties

De onderhoudsarchitectuur is ongewijzigd behouden. Alle scenario's draaiden op de definitieve configuratie: MSL-fix, M1 en M2.

| Regressie | Resultaat | Kernwaarden |
| --- | --- | --- |
| Eenmalige onderhoudsboot | **geslaagd** | Integraties gevraagd (3), runtime 0. 10 taken, 0 sockets. |
| OTA-download, 2 MiB TLS met certificaatcontrole | **geslaagd** | Minimum **155.072 B**; was 154.788 B. TLS-taak ≥ 5.196 B stack vrij. |
| Flashschrijven: afgebroken, beschadigd, geldig | **geslaagd** | `ESP_FAIL`, `ESP_ERR_INVALID_CRC` en `ESP_OK`, telkens met ongewijzigd bootslot. Minimum **150.680 B**; was 150.360 B. |
| Onderbroken update, stroomonderbreking na de laatste byte | **geslaagd** | De eerste 4 KiB van app1 bleven leeg. otadata byte-identiek. Koude start op app0. |
| Ventilatiestand tijdens onderhoud | **ongewijzigd** | unit 4 (Auto), 0 commits. |
| Proefboot en rollback met bèta 2 (1.758.736 B, `26d82fa7…`) | **geslaagd** | app1 → proefboot → terug naar app0. HAP Pair Verify en Matter CASE-subscription daarna opnieuw geslaagd. |
| Proefboot en rollback met het nieuwe Combined-image (1.922.512 B, `6ea63e37…`) | **geslaagd** | Idem, image byte voor byte gelijk aan het invoerbestand. |
| Behoud van instellingen en koppelingen | **geslaagd** | Uitschakelen en opnieuw inschakelen, andere eigenaar geweigerd, beschadigde pagina, gescheurde index, selectieve HAP-erase met standaard- en Matter-NVS byte-identiek, opnieuw koppelen. |
| Volledige Combined-regressie (`all`) | **geslaagd** | Integraties afzonderlijk, beide koppelvolgordes, gelijktijdige writes, TLS met actieve integraties, 12 HAP-herverbindingen, intrekking en opslag. |

Met beide integraties actief daalt het minimum tijdens de 2 MiB TLS-proef nu tot 98.752 B; was 91.084 B. Dat blijft boven de harde OTA-grens van 76.000/32.000 B, maar onder de screening. Daarom loopt OTA via de onderhoudsboot.

Het native Combined-image met de nieuwe lagen is 1.922.512 B: 2.768 B kleiner dan in 9889395, vooral door het vervallen van de heapmonitor. Per app-slot van 3.342.336 B blijft 1.419.824 B vrij. `tools/check_elf_tx.py` (dry-run) op die ELF: alleen `DryRunBackend` als zendbackend, `radio::sendFrame` niet gelinkt, `ELF TX reachability OK`. Er is geen bundel ondertekend en niets geïnstalleerd.

## 5. Draadloos HomeKit-beheer en beveiligd beheerkanaal

### Uitgangspunt

De eigenaar beheert HomeKit volledig via wifi en een browser. Het koppelgeheim en de SRP-verifier blijven op de ESP32 ontstaan. De verifier verlaat het apparaat nooit. De koppelcode is vertrouwelijk: wie haar tijdens het venster onderschept, kan eerder koppelen en wordt beheerder. Op HTTP is dat op een gedeeld LAN niet te voorkomen. Daarom draaien code, QR, provisioning en reset alleen over een vertrouwd HTTPS-kanaal. PRG en OLED blijven een optionele route voor wie geen HTTPS-vertrouwen heeft ingericht.

### Vertrouwen in de apparaatidentiteit

Een zelfondertekend certificaat dat de browser bij het eerste bezoek wegklikt, bewijst niets. Een aanvaller op het LAN kan dan zijn eigen certificaat tonen. Het vertrouwen moet daarom ontstaan op een moment waarop het apparaat al aantoonbaar zichzelf is. Dat moment bestaat al: de installatiewizard op het WPA2-toegangspunt van het apparaat.

- Het wachtwoord van dat toegangspunt staat alleen op het OLED.
- De routes met geheimen werken alleen via dat toegangspunt terwijl het stationsnetwerk uit is (`provision.h`).
- Langs die weg ontvangt de eigenaar vandaag al zijn versleutelde herstelsleutel.

| Optie | Identiteit aantoonbaar? | Volledig wifi na installatie? | Geheugen in normaal gebruik | Oordeel |
| --- | --- | --- | --- | --- |
| HTTP met Origin, CSRF en SameSite (huidig) | Nee | Ja | Geen extra | Onvoldoende voor code, verifierprovisioning en wachtwoord. |
| Zelfondertekend certificaat, eerste bezoek accepteren | Nee (TOFU, wegklikbaar) | Ja | HTTPS-server | Afgewezen, zie randvoorwaarde. |
| Vingerafdruk vergelijken met het OLED | Ja, fysiek | Nee | HTTPS-server | Behouden als optionele route. |
| Publieke CA via eigen domein | Ja | Vereist internet, DNS en externe dienst | HTTPS-server | Buiten scope (lokaal beheer, geen externe afhankelijkheid). |
| **Apparaateigen root met nameConstraints, geïnstalleerd vanuit de installatiewizard** | **Ja**, verankerd in de WPA2-installatie | **Ja** | HTTPS-server alleen bij beheer | **Aanbevolen.** |

### Aanbevolen ontwerp

1. **Bij installatie.** Het apparaat maakt een P-256-root en een P-256-serversleutel. De root is beperkt tot `orcon-<id>.local` en sluit alle IPv4- en IPv6-adressen uit. Daarmee kan deze root nooit een andere website of een IP-adres certificeren, ook niet als hij lekt. Het servercertificaat heeft `serverAuth` en SAN `orcon-<id>.local`.
2. **Overdracht.** De wizard levert de publieke root naast het herstelsleutelbestand: als `.cer` en voor iOS/macOS als profiel. De eigenaar installeert hem eenmalig op zijn beheerapparaten.
3. **Daarna.** De browser controleert bij elke verbinding keten, naam en geldigheid. `https://orcon-<id>.local` is een nieuwe, apparaateigen mDNS-naam naast de huidige vaste `orcon15rf.local`. De name constraint vraagt een unieke naam per apparaat. Zo hangt toegang niet af van DHCP-adressen of de router.
4. **Afdwingen.** De wachtwoordlogin, codeweergave, verifierprovisioning, HomeKit-reset en latere eigenaarsmutaties weigeren op de HTTP-listener met `403 https-required`. Ze werken alleen op de TLS-listener, met de bestaande sessie-, Origin- en CSRF-controles. Antwoorden met geheimen krijgen `Cache-Control: no-store` en HSTS. Logs en diagnostiek bevatten nooit code, verifier, sessie of privésleutels.
5. **Rotatie en eigendomsoverdracht.** Root- en serversleutel staan in NVS. Zonder flashversleuteling kan wie de flash fysiek uitleest dit ene apparaat nabootsen, maar door de nameConstraints niets anders. De root kan een nieuw servercertificaat uitgeven zonder dat de eigenaar opnieuw iets installeert. Fabrieksreset of eigendomsoverdracht wist beide sleutels samen met `orconown`. Een nieuwe eigenaar krijgt via de wizard een nieuwe root.
6. **Bestaande installaties.** Eenmalig de herstelmodus via PRG, die de wizardroutes al opent, of de OLED-vingerafdruk. Daarna is beheer volledig draadloos.

### HomeKit-beheer over dat kanaal

| Actie | Route en gedrag |
| --- | --- |
| HomeKit activeren | Bestaande owner-route. De ESP32 maakt setup-ID, salt en verifier zelf. Herstart. |
| Koppelvenster openen | `POST /api/homekit/window {"open":true}`. Het venster gaat open zoals nu (2 min, 5 pogingen, afgedwongen op de HAP-listener). Het antwoord bevat één keer de achtcijferige code en de QR-payload `X-HM://…`, met `no-store`. |
| QR en code bekijken | De browser rendert de payload als QR. Het apparaat bewaart code en payload niet buiten het venster. |
| Venster sluiten | `{"open":false}`, PRG, tijdsverloop, geslaagde koppeling of netwerkverlies. Gedrag gelijk aan nu. |
| Koppelingen beheren | Aantal en beheerdersstatus via `GET /api/homekit`. Individuele controllers verwijdert of deelt de beheerder in Woning via het standaard HAP-Pairings-protocol. De gepinde SDK heeft geen apparaatzijdige API om één controller te verwijderen. |
| Selectief resetten | De bestaande owner-gebonden HAP-erase met duurzame intentie, nu ook via HTTPS bereikbaar. |
| PRG en OLED | Optioneel. Bevestigen of code tonen voor wie geen root installeert. |

### Gemeten in Combined (QEMU)

Prototype: `qemu/https_admin.h`, alleen in de meetbuild `qemu/https.defaults`. Het gebruikt ESP-IDF `esp_https_server` en mbedTLS uit de gepinde IDF, zonder nieuwe dependencies. Het apparaat maakt beide P-256-sleutels en certificaten zelf. De runner speelt de eigenaar die alleen de geëxporteerde root vertrouwt.

| Controle | Uitkomst |
| --- | --- |
| Root en servercertificaat maken op het apparaat | 521 ms in QEMU. Heapminimum tijdens het maken: 123.484 B. |
| Verbinding met de geïnstalleerde root | TLS 1.2 geverifieerd naar `orcon-combined-fixture.local`. Keten, naam en `serverAuth` zijn gecontroleerd. |
| Andere root of nabootser, verkeerde naam, geen root | Alle drie geweigerd. |
| Zonder token of met verkeerd token | `401` |
| Root probeert `bank.example` te certificeren | OpenSSL: `permitted subtree violation` |
| Koppelvenster openen via HTTPS | Eenmalig code en `X-HM://…QEMU`, met `no-store` en HSTS. Pair Setup met die code slaagde. Daarna `{"paired":1,"window":"closed"}`, en een nieuwe openaanvraag gaf `409`. |
| Lekken van de code | Niet in de HTTP-diagnostiek en niet in de seriële log. |

| Geheugen | Waarde |
| --- | ---: |
| Vrij vóór de server (Combined, ongekoppeld) | 130.332 B |
| Server actief, rust (taak 10 KB, sockets, TLS-configuratie) | **−14.356 B** → 115.976 B, grootste blok 102.400 B |
| Minimum bij Pair Setup en Matter-commissioning met de server actief | 96.604 B |
| Minimum bij volledige TLS-handshake per cyclus met HAP, Matter en web (111 cycli, traagste 574 ms) | **85.292 B** |
| Na stoppen van de server | 128.800 B vrij, grootste blok weer 110.592 B |

De hoofdwaarde: HTTPS blijft boven de harde OTA-grens van 76.000 B, maar ver onder de screening van 108.000 B. Een permanente HTTPS-server in normaal Combined-gebruik past daarom niet.

**Aanbeveling:** start het beheerkanaal **alleen op aanvraag**, in een eenmalige beheerboot naar het model van de onderhoudsboot. Matter blijft daarin uit; HAP draait alleen als er gekoppeld wordt. Volgens de Combined-metingen houdt alleen HAP 158 KB vrij. Daarvan gaan de server (14 KB) en de handshakepiek in normaal gebruik (circa 11 KB) af. Dat laatste is afgeleid, niet als geheel gemeten. Het kanaal sluit na de handeling of na een time-out, waarna de normale boot terugkeert.

Een HTTPS-kanaal op aanvraag in normaal gebruik kan technisch, maar alleen met een expliciet geaccepteerde lagere marge. Wachtwoordlogin en dagelijkse bediening blijven tot de firmware-implementatie op het bestaande kanaal.

## 6. iPhone-proef in het virtuele lab

> Historisch. Sinds 2026-12-05 volgt de wizard de vijf standen van de afstandsbediening ([DRY-RUN.md §3](DRY-RUN.md#3-resterende-iphone-proef)). Een export van de achtstapswizard bevat geen bevestigingen en geldt niet als bewijs.

De achtstapsproef staat nu als één wizard direct onder **HomeKit** in het lab (`npm start` in `virtual/`). Gebruik een afzonderlijke testwoning met alleen het virtuele Outlet-accessoire.

1. Start **Outlet + ConfiguredName** en koppel het accessoire met de iPhone.
2. De wizard toont per stap de opdracht, de actuele gesimuleerde stand en alle HAP-writeverzoeken die binnenkomen, per verzoek gegroepeerd.
3. Klik op **Start stap** en voer de handeling op de iPhone uit. Wacht tot Woning en het lab rustig zijn en kies **Rond af · start stap N**. **Herhaal deze stap** begint dezelfde stap opnieuw; alleen de laatste poging telt.
4. Na stap 8 sluit de wizard de opname. **Exporteer JSON** levert één bestand met per stap de verzoeken, de writes en wat de gesimuleerde toelating ermee deed. Daarnaast bevat het de stand ervoor en erna en het aantal toegepaste wissels.

| Stap | Handeling |
| --- | --- |
| 1 | Tik op Stand 1 |
| 2 | Tik op Auto |
| 3 | Siri: "Zet alle stopcontacten aan." |
| 4 | Siri: "Zet alle stopcontacten uit." |
| 5 | Siri: "Zet alles in de testkamer aan." |
| 6 | Siri: "Zet alles in de testkamer uit." |
| 7 | Scène met één Orcon-stand |
| 8 | Automatisering met één Orcon-stand |

Het resultaat per write is feitelijk:

- `applied`: toegepast;
- `unchanged`: al actief;
- `rejected`: niet toegepast, bijvoorbeeld door meerdere verschillende keuzes in één batch;
- `ignored`: uit op een niet-actieve stand;
- `refused`: uitzetten van de actieve stand geweigerd.

Een stap zonder write is ook een resultaat. De wizard leidt geen gebruikersintentie af; daar bevat het protocol geen informatie voor. De export bevat geen koppelcode, IP-adressen, sessies of controlleridentiteiten.

Getest: unit- en accessoiretests in `homekit.test.mjs` met echte `onSet`-uitkomsten. Daarnaast is de volledige reeks van acht stappen end-to-end via de labserver gelopen, met `hap-controller` als controller over loopback. De Apple-uitvoer zelf is **NOT TESTED**: daarvoor zijn de iPhone en de eigenaar nodig. De RF-blokkade blijft staan tot die export is beoordeeld en er een expliciet productiebesluit ligt.

## 7. GO/NO-GO-matrix

Deze tabel vervangt de matrix in [PRODUCTION-BLOCKERS.md](PRODUCTION-BLOCKERS.md).

| Onderdeel | Oordeel | Onderbouwing | Open |
| --- | --- | --- | --- |
| Webtimeout | **GO virtueel** | Verklaard (TIME_WAIT en poorthergebruik). Fix gemeten: 30 s → 4,1 s respectievelijk 1 ms. 0 timeouts in 3.028 cycli. | Productiebesluit over `CONFIG_LWIP_TCP_MSL`. Fysieke `timewait`-proef. |
| Normaal gebruik Combined, geheugen | **Voorwaardelijk GO virtueel** | Was NO-GO: 102.308 B. Nu: minimum 108.428 B in 60 min, 110.080 B in 15 min en 110,7–113,1 KB in 300 s. Geen lekken of fragmentatiegroei. | Marge van 428 B; één gestopte poging dipte tot 106.992 B. M3 levert +4,7 KB na een hostnaambesluit. Wifi-meting. |
| Langdurige stabiliteit | **GO virtueel** | 60 min, 2.330 cycli. 155 herverbindingen en koppelwijzigingen, 0 fouten. | Langer dan 1 uur is niet uitgevoerd. Fysieke wifi-duurproef. |
| HAP na verwijderen van een koppeling | **NO-GO productie**, beperkt | Één volgende nieuwe verbinding kan een RST krijgen. Gerichte proef en mechanisme in SDK-bron aangetoond. Herstel door opnieuw verbinden. | Generatiecontrole bij uitgestelde socketsluiting (SDK-aanroep en `closePairWindow`). |
| Onderhoudsboot en OTA-writer | **GO virtueel** | TLS-minimum 155.072 B, na flash 150.680 B. Foutpaden en stroomonderbreking correct. Ventilatiestand ongewijzigd. | Ondertekende OTA over wifi met echte sleutel. |
| A/B en rollback met behoud van koppelingen | **GO virtueel**, **NO-GO kandidaat** | Bèta 2 en het nieuwe Combined-image: proefboot, terugval, HAP en Matter weer verbonden. | Fysieke proefboot met wifi-bevestiging. Kandidaat pas na toestemming. |
| HomeKit-only reset en intrekken | **GO virtueel** | Opslag-regressie opnieuw geslaagd. | Echte reset via de owner-UI. |
| Draadloos HomeKit-beheer | **GO virtueel** voor ontwerp en prototype. **NO-GO productie** tot de firmware-implementatie. | Venster, code en QR over geverifieerde HTTPS, daarna koppeling geslaagd. Code lekt niet. PRG/OLED optioneel. | Firmware-implementatie met bestaande owner-sessie. Rootexport in de installatiewizard. |
| HTTPS-beheerkanaal | **GO** als beheerboot op aanvraag. **NO-GO** permanent in normaal gebruik. | Identiteit verankerd in de WPA2-installatie, nameConstraints bewezen, +14,4 KB in rust, minimum 85.292 B onder load. | Browsers en root-installatie op iOS, macOS, Android en Windows. Bestaande installaties eenmalig via herstelmodus of OLED. |
| Eigendomsoverdracht | **NO-GO productie** | Ongewijzigd ten opzichte van 9889395. | Nieuwe-eigenaarsketen via bèta 2 en de wizard. |
| iPhone-proef | **GO** voor de wizard. Apple-uitvoer **NOT TESTED**. | Wizard, export en end-to-end-run in het lab werken. | Uitvoering door de eigenaar. |
| Outlet en RF | **NO-GO** voor RF | Een losse geautoriseerde On-write blijft ambigu. Er zijn geen nieuwe heuristieken toegevoegd. | Beoordeling van de iPhone-export en een expliciet productiebesluit. |

## 8. Alleen op de fysieke Heltec te valideren

- **Wifi in plaats van OpenETH.** De wifidriver heeft eigen statische en dynamische RX-buffers, herverbindingen en energiebeheer. De QEMU-piek komt juist uit netwerkbuffering. Meet heapminimum, grootste blok en de stacks van loop, CHIP, HAP-HTTPD en telemetrie tijdens dual-protocolbelasting en een wifi-herverbinding. Hanteer dezelfde 108.000/48.000 B-screening en de harde OTA-grens van 76.000/32.000 B.
- **TIME_WAIT van 4 s met echte clients.** Herhaal de `timewait`-proef tegen het apparaat vanaf een Linux- of Android-client, en meet de laadtijd van de owner-UI.
- **Stackmarges met wifi in de aanroepketen.** Met core locking loopt lwIP-verzending via de wifidriver op de stack van de aanroepende taak. Vooral de HAP-HTTPD-marge van 2,8 KB en de telemetriemarge van 0,6 KB moeten fysiek worden bevestigd.
- **Ondertekende OTA en A/B-terugval met behoud van instellingen.** Inclusief de echte releasesleutel, wifi-bevestiging van de proefboot en een stroomonderbreking tijdens het flashen.
- **HTTPS en root-installatie** op iOS, macOS, Android en Windows, met `orcon-<id>.local` via de echte mDNS-responder.
- **Apple Woning en Siri.** De acht stappen van de iPhone-proef met de echte Apple-controllers.

## 9. Eerstvolgende veilige beslismoment

### Weggenomen of met een gemeten ontwerp afgedekt

- De webtimeout is verklaard en opgelost.
- Normaal gebruik haalt de screeningsgrens in de voltooide 5-, 15- en 60-minutenproeven. Er zijn geen lekken of fragmentatiegroei.
- Onderhoud, OTA-writer, onderbreking en A/B-terugval regresseren niet.
- Draadloos HomeKit-beheer werkt als geverifieerd HTTPS-prototype.
- De iPhone-wizard is klaar voor gebruik.

### Nog open

**Virtueel, maar met een besluit van de eigenaar:**

1. **Marge van normaal gebruik.** Het minimum ligt 428 B boven de grens, en één gestopte poging kwam er 1 KB onder. M3, één mDNS-responder, levert gemeten 4,7 KB. Daarvoor is een keuze nodig over de Orcon-hostnaam naast de MAC-afgeleide Matter-hostnaam (hoofdstuk 2).
2. **Reset na het verwijderen van een koppeling.** De oplossing is een generatiecontrole bij uitgestelde socketsluiting in de adapter (hoofdstuk 3). Die is te implementeren en virtueel te testen.
3. **Firmware-implementatie van het HTTPS-beheerkanaal.** Als beheerboot op aanvraag, met rootexport in de installatiewizard (hoofdstuk 5).

**Alleen fysiek:** zie hoofdstuk 8.

### Voorgestelde volgorde

1. De eigenaar voert de iPhone-proef uit en deelt de export. De RF-blokkade blijft tot die is beoordeeld.
2. Besluit over M3 en de hostnaam, en akkoord op het ontwerp van het HTTPS-beheerkanaal.
3. Daarna, afzonderlijk, toestemming om een OTA-kandidaat te bouwen en te ondertekenen. Die is in deze fase bewust niet voorbereid: geen ondertekening, geen installatie, niets op de Heltec, bèta 2 ongewijzigd.

## Reproduceren

Gebruik de gepinde SDK, een lokaal npm-prefix met `hap-controller` 0.10.2, en de lokale images uit `idf/build/beta2-validation` en `idf/build/native-combined`. Resultaten staan onder `idf/build/native-qemu-combined/results/<scenario>/`, inclusief `*-bridge.log` en `*-tap-tcp.log` (alleen TCP-headers).

```sh
export ORCON_HAP_SDK=/pad/naar/esp-homekit-sdk ORCON_HAP_CLIENT=/pad/naar/testclient-prefix
q=experiments/apple-home-ux/native/qemu
$q/build-combined.sh                                    # definitieve configuratie
node $q/test-combined.mjs timewait                      # deterministische TIME_WAIT-proef
ORCON_SOAK_MS=300000 node $q/test-combined.mjs soak     # vergelijkbare 300 s-belasting
ORCON_SOAK_PROFILE=extended ORCON_SOAK_MS=3600000 node $q/test-combined.mjs soak
ORCON_SOAK_PROFILE=extended ORCON_SOAK_VISITOR_EVERY=10 ORCON_SOAK_MS=300000 node $q/test-combined.mjs soak  # verwijderreset
ORCON_BETA2_IMAGE=idf/build/beta2-validation/orcon_15rf.bin node $q/test-combined.mjs maintenance
ORCON_TRIAL_IMAGE=idf/build/native-combined/orcon_15rf.bin node $q/test-combined.mjs trial
node $q/test-combined.mjs storage && node $q/test-combined.mjs all
ORCON_COMBINED_EXTRA_DEFAULTS=$q/https.defaults $q/build-combined.sh && node $q/test-combined.mjs https
ORCON_COMBINED_EXTRA_DEFAULTS=$q/variants/platform-mdns.defaults $q/build-combined.sh   # M3 bovenop M1 + M2
ORCON_COMBINED_EXTRA_DEFAULTS=$q/attribution.defaults $q/build-combined.sh && ORCON_ATTRIBUTION=1 node $q/test-combined.mjs soak
```

`variants/hap-stack.defaults` (M1) en `variants/no-heapmon.defaults` (M2) leggen de afzonderlijk gemeten wijzigingen vast. Die meting liep vóór M1 en M2 in `hap.defaults` en `memory.defaults` stonden. `build-combined.sh` maakt `sdkconfig` opnieuw zodra een laag of de inhoud ervan wijzigt. De varianten- en meetlagen komen nooit in de firmware. Combined-firmware: `experiments/apple-home-ux/native/build.sh combined`. Wizard: `npm test` en `npm start` in `virtual/`.
