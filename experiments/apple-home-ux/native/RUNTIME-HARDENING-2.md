# Combined, ronde 2: HAP-sessiefix, mDNS, geheugen, TIME_WAIT en de HTTPS-beheerboot

Deze ronde werkt verder vanaf `98c1927` op `research/matter-advanced-apple-home-ux` en richt zich alleen op de concrete blokkades uit de opdracht van 5 december 2026. De vorige ronde staat in [RUNTIME-HARDENING.md](RUNTIME-HARDENING.md); die blijft het verslag van de webtimeout, M1 en M2.

Alle metingen zijn virtueel:

- QEMU met OpenETH en de echte ESP-Matter-stack;
- de gepinde Espressif HAP-SDK `3b1229f`, met de patch uit hoofdstuk 2 toegepast op een kopie;
- `hap-controller` 0.10.2, Node 24, OpenSSL 4.1, LibreSSL 3.3.6 en Apple Security.framework (macOS 27.2).

Er is niets geïnstalleerd, ondertekend, gepusht of naar een Heltec verstuurd. Bèta 2, de productieconfiguratie in `idf/config` en de productiekoppelingen zijn ongewijzigd. Er is geen RF uitgezonden.

## Samenvatting

- **HAP-SDK-reset opgelost.** De uitgestelde sluiting op socketnummer of sessieslot zat op vijf plekken: verwijderen, door de client gesloten verbinding, Pair Setup-time-out, IDF-LRU en het eigen koppelvenster. Een patch (+205/−14 regels) laat sluiten nu alleen werken op een verbindingsgeneratie, synchroon in de HTTPD-taak. Een ingetrokken controller krijgt direct 470. Een deterministische regressietest reproduceert de fout ongepatcht 10/10 en gepatcht 0/20.
- **Twee bugs die eerdere tests niet konden zien.**
  - HAP was na het eerste verbergen niet meer via Bonjour vindbaar, zodat een iPhone niet had kunnen koppelen.
  - `leave()` van de beheerboot kon door een unsigned onderloop direct na een login eindigen.
  - Beide zijn hersteld en getest.
- **M3 overgenomen met behoud van `orcon15rf.local`:** +4,2 KB in rust, +5,2 KB op het minimum. Bonjour, Matter-discovery en de hostnaam zijn getest via IPv4 en IPv6.
- **Geheugen.** De screeningsgrens is gehaald: 60 minuten 111.988 B (was 108.428 B, marge 428 B). Het optimalisatiedoel van 116.192 B is niet gehaald (4–6 KB tekort) zonder grenzen te verlagen. Over 4 uur (10.056 cycli, 0 fouten) is het minimum 110.084 B, dus 2.084 B marge. De heap is vlak (−20 B per uur); de heapdaling van de vorige ronde is niet gereproduceerd. Een eerste 4-uurspoging liep vast op een fout die alleen in de QEMU-driver zit; die is in de fixture hersteld.
- **Stackmarges.** HAP-HTTPD 2,8 KB, ook onder stress. Telemetrie 564 B, vast pad. De timertaak gaat bij CHIP's uurlijkse NVS-schrijfactie tot 480 B; advies +512 B.
- **TIME_WAIT.** Vier MSL-waarden vergeleken, alle zonder fouten, ook bij teruggespeelde oude segmenten en onder netem. Advies voor een latere productiebeslissing: MSL 5.000. De productieconfiguratie is ongewijzigd.
- **HTTPS-beheerboot geïntegreerd.** Matter is uit, HAP draait, login gaat met het eigenaarssleutelbestand (niet met het HTTP-wachtwoord). Alles is via wifi te doen: QR en code, koppelen, intrekken, reset en terug. Alle automatische terugkeerpaden zijn getest. Minimum tijdens koppelen: 120,2 KB.
- **Certificaatvertrouwen.** Name Constraints worden afgedwongen door Apple, OpenSSL, Node en LibreSSL, en volgens Microsoft-documentatie ook door Chromium en Edge. Voor Android en Windows-apps zijn ze niet aantoonbaar. Daarom tekent de root nu maar één keer en wordt de sleutel vernietigd. Een geïnstalleerde Orcon-root kan dan nergens anders voor gebruikt worden.
- **PQC alleen op de roadmap.** Het algoritmelabel in de TLS-identiteit is de enige voorbereiding.
- **Regressies geslaagd.** OTA-onderhoud, opslag, eigendom, proefboot (bèta 2 en nieuwe firmware), de volledige regressie en RF-veiligheid. Er is geen OTA-kandidaat voorbereid.


## 1. Besluiten van de eigenaar en wat ermee gedaan is

| Besluit | Uitvoering in deze ronde |
| --- | --- |
| M1 akkoord, mits voldoende stackmarge | Gerichte stack-stresstest van de HAP-HTTPD-taak toegevoegd (hoofdstuk 4). |
| M2 akkoord, mits minimale diagnostiek blijft | Mislukte allocaties en de stackmarges van timer- en telemetrietaak staan nu in de owner-status, zonder heapmonitor (hoofdstuk 4). |
| M3 alleen met behoud van `orcon15rf.local` | Eén responder met de Orcon-naam als gedelegeerde hostnaam (hoofdstuk 3). |
| HTTPS via een tijdelijke beheerboot | Geïntegreerd en in QEMU getest (hoofdstuk 6). |
| HAP-SDK-reset oplossen vóór een kandidaat | Opgelost met een kleine SDK-patch en een deterministische regressietest (hoofdstuk 2). |
| TIME_WAIT voorlopig alleen in onderzoeksbuilds | Ongewijzigd beperkt tot `web.defaults`; vier waarden vergeleken (hoofdstuk 5). |
| Geen OTA-kandidaat, RF blijft geblokkeerd | Nageleefd. |
| PQC alleen als roadmap | Niet geïmplementeerd; wel een algoritmelabel in de TLS-identiteit (hoofdstuk 11). |

## 2. HAP-SDK: sessieveilig sluiten

### Oorzaak, in de bron vastgesteld

In ESP-IDF 5.5.5 zoekt `httpd_sess_trigger_close(server, fd)` het sessieslot op dat bij dat moment bij het socketnummer hoort. Daarna zet het `httpd_sess_close(slot)` in de werkwachtrij van de HTTPD-taak. De bewaking in `httpd_sess_close` herkent alleen een vrij slot. Een slot dat intussen is vrijgegeven en door een nieuwe verbinding hergebruikt, ziet er geldig uit. De uitgestelde sluiting treft dan die nieuwe verbinding.

Dezelfde fout komt via vijf wegen binnen:

| Pad | Waar | Wanneer |
| --- | --- | --- |
| Koppeling verwijderd | `hap_close_sessions_of_ctrl` | Een beheerder verwijdert een controller. |
| Verbinding door client gesloten | `hap_session_error` → `hap_close_session` | Elke keer dat een geverifieerde client zijn verbinding sluit. Dit verklaart ook de RST's na het verwijderen uit de vorige ronde. |
| Pair Setup-time-out | `hap_pair_setup_timeout`, in de timertaak | Na inactiviteit. Leest daarbij ook een context die de HTTPD-taak kan vrijgeven (use-after-free). |
| LRU-opruiming van IDF | `httpd_sess_close_lru`, intern in IDF | Als alle acht HAP-slots bezet zijn, bijvoorbeeld in een huis met veel Apple-apparaten. |
| Eigen code | `openPairWindow` en `closePairWindow` | Sloten een opgeslagen socketnummer vanuit de looptaak. |

Daarnaast kon een ingetrokken controller op zijn nog open verbinding gewoon lezen en schrijven totdat de uitgestelde sluiting liep.

### Oplossing

[hap-sdk.patch](hap-sdk.patch) wordt bij elke build op een kopie van de gepinde, schoon geverifieerde checkout toegepast (`git apply`, faalt hard als de patch niet past). Hij raakt 9 bestanden, +205/−14 regels.

- **Verbindingsgeneratie.** Elke geaccepteerde HAP-verbinding krijgt in `open_fn` een generatie. `close_fn` wist die weer. Een sluitopdracht noemt een token (generatie plus socketindex) en werkt alleen zolang die generatie het socket nog bezit.
- **Synchroon sluiten in de HTTPD-taak.** De werkopdracht controleert de generatie en doet direct `shutdown(fd, SHUT_RDWR)`. Het socketnummer blijft gereserveerd totdat de HTTPD-taak de sessie zelf verwijdert, dus geen andere verbinding kan geraakt worden. De patch maakt zelf geen SDK-objecten vrij; dat blijft het gewone pad van de SDK.
- **Direct intrekken.** Een sessie krijgt de markering `closing`. `hap_is_req_secure` en `hap_is_req_admin` weigeren dan (470), en events worden overgeslagen. De sessie blijft versleuteld, zodat het antwoord op de eigen intrekking nog correct aankomt.
- **Timer zonder contexttoegang.** De Pair Setup-timer draagt de verbindingstoken in plaats van een contextpointer.
- **Veilige LRU.** IDF's `lru_purge_enable` staat uit. Wordt de tabel vol, dan beëindigt `open_fn` direct de minst recent gebruikte andere verbinding via dezelfde `shutdown`. Ontvangen en verzonden HAP-verkeer telt als gebruik, zodat een geabonneerde hub niet als eerste gaat. Gevolg: er blijft altijd één slot vrij, dus zeven gelijktijdige controllers in plaats van acht. Daarmee blijft ook elke geverifieerde sessie binnen de acht sessies die de SDK bijhoudt, zodat intrekken haar altijd vindt.
- **HAP weer aankondigen.** Ontbreekt de dienst `_hap._tcp` (de adapter verbergt hem buiten het koppelvenster), dan voegt de aankondiging hem opnieuw toe in plaats van alleen de TXT-records bij te werken (hoofdstuk 3).
- **Koppelingsbeheer voor de beheerboot.** `hap_get_paired_controllers` en `hap_remove_paired_controller`, met precies de effecten van het HAP-protocolbericht Remove Pairing. Ze draaien in de HTTPD-taak.

De eigen code gebruikt dezelfde tokens: `PairWindow` bewaart een verbindingstoken in plaats van een socketnummer.

### Deterministische regressietest

`node qemu/test-combined.mjs revoke`. Een fixture-only linker-wrap houdt de HTTPD-werkwachtrij van HAP vast totdat de test hem vrijgeeft (`q`/`Q`). Daarmee bepaalt de test of een slot en socketnummer hergebruikt worden voordat een uitgestelde sluiting loopt.

| Onderdeel | Ongepatcht (`98c1927`) | Gepatcht |
| --- | --- | --- |
| Koppelvenster sluiten na hergebruik van het socketnummer (2 rondes) | 2/2 raakt de nieuwe verbinding | 0/2 |
| Ingetrokken controller leest op oude verbinding (10 rondes, wachtrij vastgehouden) | 10/10 lezen geslaagd | 10/10 geweigerd met 470 |
| Nieuwe verbinding na verwijdering gesloten (10 rondes, wachtrij vastgehouden) | 10/10 | 0/10 |
| Zelfde zonder vasthouden (10 rondes) | 0/10 in deze run | 0/10 |
| Open gebleven ingetrokken verbinding wordt gesloten | ja | ja (token klopt) |
| Ingetrokken controller verbindt opnieuw | geweigerd (M4: Error 2) | geweigerd (M4: Error 2) |
| Beheerder verwijdert zichzelf (3 rondes) | 1/3 slaagt, 2/3 vastgelopen | 3/3: versleuteld antwoord, daarna geen toegang |
| Volle tabel, LRU-slachtoffer verdwijnt zelf (3 rondes) | niet zuiver meetbaar (zie onder) | 3/3: nieuwe verbinding blijft |
| Gelijktijdige sessies (geabonneerde beheerder, gast) | beheerder verbroken | ongestoord |

In de ongepatchte rondes waarin de oude verbinding open bleef, sloot ook steeds een tweede vastgehouden item de nieuwe verbinding. Dat bleek het pad `hap_session_error` van de beheerdersverbinding, die `hap-controller` na het verwijderen zelf sluit.

De volle-tabelrondes op de ongepatchte build waren niet zuiver meetbaar. De testclient lekte per ronde één verbinding (zie hieronder), en de IDF-LRU had de geabonneerde beheerder al eerder verwijderd.

### Gevonden in de testclient

`hap-controller` 0.10.2 sluit een verbinding met mislukte Pair Verify nooit. Elke geweigerde poging van een ingetrokken controller hield daardoor een HAP-slot bezet, totdat de LRU het opruimde. De runner sluit zo'n verbinding nu zelf, zoals een echte controller doet. De omweg uit de vorige ronde is weg: 2 s rust na een verwijdering en één herhaalpoging.

### Niet bereikbaar in Orcon, wel in de SDK

`hap_close_all_sessions` vanuit de hap-looptaak (bij `hap_reset_*` en netwerkwissels) leest de sessietabel buiten de HTTPD-taak. Orcon roept die functies niet aan: de HomeKit-reset wist de eigen opslag bij een stilstaande HAP. Dit pad is daarom niet gewijzigd.

## 3. M3: één mDNS-responder met behoud van `orcon15rf.local`

### Waarom de vorige poging de hostnaam kostte

Met `CONFIG_USE_MINIMAL_MDNS=n` publiceert CHIP via de mDNS-responder van ESP-IDF, die Orcon en HAP al gebruiken. Daardoor verdwijnt CHIP's eigen tweede responder. Maar `EspDnssdPublishService` (ESP32DnssdImpl.cpp, ESP-Matter release-v1.6) roept vóór elke dienst `mdns_hostname_set(<MAC-naam>)` aan. De Matter-specificatie wil een hostnaam die van een link-layeradres is afgeleid. Die aanroep verving `orcon15rf`.

### Oplossing zonder CHIP te wijzigen

[orcon_hap/mdns_host.cpp](orcon_hap/mdns_host.cpp) is een linker-wrap van `mdns_hostname_set`, in dezelfde stijl als de bestaande HAP-wraps.

- **Registratie.** Orcon registreert vooraf zijn naam met `mdns_host::keep("orcon15rf")`.
- **CHIP krijgt de primaire hostnaam.** Vraagt CHIP een andere naam, dan wordt dat de primaire hostnaam van de responder. Matter-records houden zo een specificatieconforme SRV-target.
- **De Orcon-naam blijft bestaan.** `orcon15rf` blijft beschikbaar als gedelegeerde hostnaam (`mdns_delegate_hostname_add`), met de actuele IPv4- en alle IPv6-adressen van de STA- of Ethernet-interface.
- **Adressen blijven actueel.** Elke volgende aanroep controleert die adressen en werkt ze bij als ze echt veranderd zijn (`mdns_delegate_hostname_set_address`). CHIP publiceert opnieuw na elke adreswijziging, Orcon na elke herverbinding. Een DHCP-wissel volgt dus vanzelf, zonder aannames over de router.
- **Zonder CHIP verandert er niets.** Zonder CHIP-aanroep blijft `orcon15rf` de gewone hostnaam: bij alleen HAP, in de onderhoudsboot en in de beheerboot.
- **Gebruikte interfaces.** Alleen ondersteunde, publieke interfaces van mDNS 1.15.1 (`espressif/mdns`, gepind).

HAP's `_hap._tcp` en Orcons eigen diensten wijzen daarna naar de Matter-hostnaam. Dat maakt voor HomeKit niet uit, want Bonjour volgt de SRV. De webinterface blijft bereikbaar op `orcon15rf.local`.

### Een tweede fout die de mDNS-test blootlegde

De adapter verwijdert `_hap._tcp` terecht zolang het apparaat ongekoppeld is en er geen koppelvenster open staat. De SDK onthoudt echter in een interne vlag dat de dienst al aangekondigd is. Latere aankondigingen (venster open, na het koppelen) werkten daarna alleen nog de TXT-records bij van een dienst die niet meer bestond.

Gevolg: een iPhone zou het accessoire via Bonjour niet vinden om te koppelen. Dit gold ook al vóór M3. De eerdere tests verbonden rechtstreeks via IP, en mijn eerste mDNS-test telde "geen antwoord" per vergissing als antwoord.

Herstel:

- in [hap-sdk.patch](hap-sdk.patch) voegt de aankondiging de dienst opnieuw toe als hij ontbreekt;
- de adapter controleert eens per seconde dat de dienst alleen zichtbaar is als het apparaat gekoppeld is of het venster open staat;
- de gedelegeerde hostnaam wordt alleen bijgewerkt bij een echte adreswijziging, zodat er geen onnodige nieuwe aankondigingen zijn.

### Validatie (`node qemu/test-combined.mjs mdns`, definitieve build)

De test vraagt de records op zoals een Bonjour-resolver dat doet: eenmalige mDNS-queries via IPv4 (224.0.0.251) en IPv6 (ff02::fb). Eerst PTR, dan per instantie SRV en TXT, dan per doel A en AAAA.

| Record | Vóór commissioning, venster open | Na commissioning en HAP-koppeling |
| --- | --- | --- |
| `orcon-combined-fixture.local` A en AAAA (IPv4 en IPv6) | 192.0.2.2 en fe80::…3456 | idem |
| `_hap._tcp` via IPv4 en IPv6 | `Orcon ventilator`, poort 51826, `sf=1`, target de Matter-hostnaam | idem, `sf=0` |
| `_hap._tcp` na sluiten van het venster (ongekoppeld) | geen record | — |
| `_matterc._udp` (commissionable) | instantie, poort 5540, TXT met D en CM | — (venster dicht) |
| `_matter._tcp` (operational) | — | eigen record `…-0000000000007201`, poort 5540 |

Commissioning met `chip-tool pairing onnetwork-long` (zoekt via DNS-SD) slaagde, net als de Matter-subscription en -write daarna. Ook HAP Pair Setup, lezen via HAP en de webinterface via IP werkten.

Identiteit en koppelingen staan in dezelfde NVS-gebieden en zijn niet aangeraakt. Tijdens het hele M3-onderzoek is de hostnaam van het apparaat niet veranderd.

**Besluit: M3 overgenomen in `memory.defaults` (alleen Combined).** De stack van de mDNS-taak heeft in de 4-uurstest minimaal 1.312 B vrij van 4.096 B (was 2,8 KB).

## 4. Geheugen en langdurige stabiliteit

### Varianten (twee onafhankelijke runs van 300 s, basisprofiel)

| Variant | Vrij in rust | Minimum, run a / b | Fouten |
| --- | ---: | ---: | ---: |
| Vorige ronde: M1 + M2 | 131,0 KB | 111.692 / 110.696 B | 0 |
| B0: + SDK-patch, beheerboot, hostname-wrap (twee responders) | 129,4 KB | 108.544 / 110.092 B | 0 |
| **M3**: + één mDNS-responder met behoud van de hostnaam | **133,5 KB** | **113.860 / 115.044 B** | 0 |
| M4: M3 + lwIP-ontvangstwachtrij 32 → 16 | 133,5 KB | 114.868 / 114.916 B | 0 |

- **B0 kost permanent ongeveer 1,6 KB statisch RAM.** Uit de ELF: ongeveer 1,0 KB was alleen fixture (bewijscertificaat en vasthoudbuffer) en ongeveer 0,6 KB firmware-relevant. Daarna zijn de alleen-beheerboot-status (sessies, vingerafdruk, origin en serversleutel) en de fixturebuffer naar de heap verplaatst. In normaal gebruik blijft ongeveer 0,25 KB over: verbindingstabellen en hostnamen.
- **M3 levert +4,2 KB in rust en +5,2 KB op het minimum** ten opzichte van B0. Overgenomen.
- **M4 niet overgenomen.** Gemiddeld +0,44 KB, binnen de spreiding van M3 (1,2 KB). Het verandert het dropgedrag zonder aantoonbare winst.

### Duurtests op de definitieve build

Uitgebreid profiel. Elke cyclus combineert:

- een webaanvraag (om de drie een diagnoseaanvraag van 620 B);
- een nieuwe HAP-verbinding met Pair Verify en lezen;
- een HAP-write van de tweede controller;
- een Matter-write.

Daarnaast elke 40 cycli een nieuwe Matter-controller (nieuwe CASE-sessie en subscription) en een HAP-herabonnering. Elke 60 cycli voegt een beheerder een derde controller toe, die leest, wordt ingetrokken en daarna geweigerd. Sinds de SDK-patch gebeurt dat alles zonder de rustpauze van 2 s en zonder herhaalpoging.

| Run | Build | Cycli | Matter / HAP / derde controller | Fouten | Laagste minimum | Grootste blok | Trend vrije heap (eerste en laatste vijfde) | Vrije blokken |
| --- | --- | ---: | --- | ---: | ---: | ---: | --- | --- |
| 15 min | `296d1fb4` | 631 | 16 / 15 / 11 | 0 | 111.816 B | 110.592 B | 133.696 → 133.628 B | 18–25 |
| 60 min | `296d1fb4` | 2.523 | 63 / 63 / 42 | 0 | 111.988 B | 110.592 B | 133.736 → 133.728 B (+0,2 KB/uur) | 13–24 |
| 240 min, eerste poging | `296d1fb4` | afgebroken na 11 min | — | QEMU-crash (zie onder) | 111.832 B tot dan | — | — | — |
| 240 min, herhaling | `3b41302c` (alleen de OpenETH-logfix verschilt) | 10.056 | 251 / 251 / 168 | 0 | 110.084 B | 110.592 B | 133.680 → 133.456 B (−20 B/uur) | 12–26 |

Geen enkele mislukte allocatie (`alloc_failures=0`) in alle runs. Het aantal sockets bleef maximaal 6. De client lekt geen verbindingen meer (hoofdstuk 2), en de HAP-tabel liep niet meer vol.

**Afgebroken eerste 4-uurspoging.** Na 643 s een paniek "Cache disabled but cached memory region accessed" in `emac_opencores_isr_handler`. Dat is de interrupt-handler van de QEMU-Ethernetdriver OpenETH in ESP-IDF 5.5.5. Bij een volle ontvangstring logt hij met `ESP_EARLY_LOGW`, waarvan formaat en tag in flash staan. Viel dat samen met een NVS-schrijfactie (Matter `FanMode` opslaan, cache uit), dan crashte de fixture. De herstart daarna hing in de bekende QEMU-reset-lus.

- **Bestond al.** "RX frame dropped" stond al 6× in de 60-minutenrun van de vorige ronde, toen zonder samenloop.
- **Niet in de firmware.** OpenETH bestaat alleen in QEMU; de Heltec gebruikt wifi.
- **Herstel, alleen in de fixture.** Waarschuwingslogs van `esp_eth` worden weggecompileerd. Het gedropte frame valt dan stil weg, zoals daarvoor ook, en TCP of MRP herstelt het. Dit heeft geen invloed op het geheugen.

### Screeningsgrens en optimalisatiedoel

| Grens | Waarde | Gehaald? |
| --- | ---: | --- |
| Heap-screeningsgrens | 108.000 B | Ja. 60 min: 111.988 B. 4 uur: 110.084 B, **2.084 B marge** (vorige ronde 428 B na 60 min). |
| Grootste vrije blok | 48.000 B | Ja. 110.592 B in elke sample. |
| Optimalisatiedoel (grens + 8.192 B) | 116.192 B | **Nee.** 300 s-runs 113,9–115,0 KB, 60 min 112,0 KB, 4 uur 110,1 KB: 4,2–6,1 KB tekort. |

**Waar het minimum vandaan komt.** Het minimum ontstaat, zoals in de vorige ronde, bij gelijktijdige netwerkpieken (OpenETH-ontvangstbuffers van 1.522 B en CHIP-pakketbuffers). Dat is een QEMU-model; wifi buffert op de Heltec anders.

Wat de resterende 4–6 KB zou opleveren, verlaagt een grens of verzwakt diagnose of veiligheid:

- de CHIP- of HAP-stack nog kleiner;
- kleinere TCP-vensters, met gevolgen voor de OTA-snelheid;
- M4.

Volgens de opdracht is dat niet gedaan.

### Heapdaling van 0,7 KB per uur (vorige ronde)

Niet gereproduceerd:

- de 60-minutenrun komt uit op +0,2 KB per uur, met de mediaan van het eerste en het laatste vijfde gelijk (133.736 en 133.728 B);
- het aantal vrije blokken schommelt zonder trend;
- het grootste blok blijft gelijk.

Dat wijst op meetvariatie in kortere runs, niet op een lek of op fragmentatie.

De 4-uurstest bevestigt dat:

- trend −20 B per uur;
- uurmedianen van de vrije heap 133.684, 133.480, 133.540 en 133.452 B;
- vrije blokken 12–26 zonder trend;
- grootste blok steeds 110.592 B.

Na het eerste uur is de heap vlak. De kleine stap van ongeveer 200 B in het eerste uur past bij het opbouwen van sessie- en recordcaches, niet bij een lek. Wel zakt het laagste minimum in langere runs verder (300 s ±114 KB, 60 min 112,0 KB, 4 uur 110,1 KB). Elk extra uur geeft meer kans op een samenloop van netwerkpieken; dat is geen dalende basislijn.

### Stackmarges

Laagste vrije stack over de duurtests:

| Taak | Grootte | Vrij | Oorzaak en beoordeling |
| --- | ---: | ---: | --- |
| HAP-HTTPD (M1) | 9.216 B | 2.816 B | Stress-test met de zwaarste verzoekvormen (inventaris, lezen met alle opties, namen van 64 tekens, gelijktijdige writes met events): 2.820 B, dus niet dieper. **M1 houdt stand.** |
| Timertaak (`Tmr Svc`) | 2.048 B | **480 B** (60 min), 544 B (4 uur) | CHIP's uurlijkse `tOpHrs`-timer schrijft de bedrijfsuren naar NVS in de timertaak (ConfigurationManagerImpl, ESP32). Gemeten met `T` (dezelfde schrijfactie nu): 576 B vrij. In de 60-minutenrun bij de echte uurlijkse aanroep 480 B, vermoedelijk door NVS-paginabeheer. Hetzelfde pad draait ook in de Matter-firmware van bèta 2. Zie besluit 2 in hoofdstuk 10. |
| Telemetrie (`orcon_mtr`, productiecomponent) | 3.072 B | 532 B | Vast pad elke 60 s: regel van 768 B, `printf`, `nvs_get_stats`. Over alle runs 532–620 B. Niet gewijzigd, want het is productiecode. |
| mDNS (M3) | 4.096 B | 1.312 B (4 uur) | Draagt nu ook de CHIP-records (was 2,8 KB). 32 % marge; in kortere runs 1.616–1.984 B. |
| CHIP | 8.192 B | 1.800 B | Ongewijzigd t.o.v. de vorige ronde. |
| HAP-loop | — | 2.420 B | |
| HTTPS-beheer (alleen in de beheerboot) | 10.240 B | 6.124 B | Na de sleutelcontrole. |

### Waarneembaarheid zonder heapmonitor (M2)

De owner-status (`GET /api/native-probe`) en de fixturemetingen tonen nu:

- `alloc_failures` en `alloc_last_failed`, via `heap_caps_register_failed_alloc_callback`;
- `timer_stack_free` en `telemetry_stack_free`;
- naast het bestaande minimum, het grootste blok, de HAP-stacks en de loop-stack.

Zo blijft een mislukte allocatie of een krappe stack ook op de Heltec via wifi zichtbaar. Er komen geen geheimen in.


## 5. TIME_WAIT: welke MSL

**De productieconfiguratie is niet gewijzigd.** `CONFIG_LWIP_TCP_MSL=2000` staat nog steeds alleen in `web.defaults` van de onderzoeksbuilds.

### Vergelijking (`node qemu/test-combined.mjs msl`, één build per waarde)

| MSL | TIME_WAIT | Zelfde bronpoort opnieuw na 1 / 6 / 12 / 35 s | Teruggespeeld oud segment na TIME_WAIT | 24 webclients tegelijk, 5 rondes | 2 min web, HAP en Matter onder netem | TLS-download 2 MB onder netem |
| ---: | ---: | --- | --- | --- | --- | --- |
| 60.000 (ESP-IDF-standaard) | 120 s | > 30 s / > 30 s / > 30 s / > 30 s | 200 OK | 0 fouten, traagste 5,2 s | 0 van 94 cycli | OK |
| 15.000 | 30 s | > 30 s / > 30 s / > 30 s / 1 ms | 200 OK | 0, 5,2 s | 0 van 93 | OK |
| 5.000 | 10 s | 10,2 s / 6,2 s / 1 ms / 1 ms | 200 OK | 0, 5,4 s | 0 van 93 | OK |
| 2.000 (onderzoeksbuilds) | 4 s | 4,1 s / 1 ms / 1 ms / 1 ms | 200 OK | 0, 5,4 s | 0 van 93 | OK |

Toelichting bij de tests:

- **Teruggespeeld oud segment.** De proef neemt het verzoeksegment van een oude verbinding op tap0 op. Na afloop van TIME_WAIT speelt ze het byte voor byte opnieuw af in een nieuwe verbinding vanaf dezelfde bronpoort. Dit is precies het risico dat een korte MSL neemt.
- **Webclients tegelijk.** De traagste aanvraag van ongeveer 5,2 s komt doordat Arduino's WebServer aanvragen na elkaar afhandelt. Dat staat los van MSL.
- **netem.** Op tap0 naar het apparaat: 40 ± 25 ms vertraging, 5 % duplicaten en 10 % herordening.

### Interpretatie

- **Hoe lang hapert een verbinding?** Een haperende verbinding wacht op de rest van TIME_WAIT plus de SYN-herhaling van de client. Bij 60 s en 15 s duurt dat langer dan de 15 s die de runner toestaat; daar komen de echte webtime-outs vandaan. Bij 5 s duurt het hooguit ongeveer 10 s, bij 2 s hooguit ongeveer 4 s.
- **Hoe vaak gebeurt het?** Het treft alleen een client die binnen TIME_WAIT toevallig dezelfde bronpoort kiest. Bij een webpagina die elke 2 s pollt (0,5 verbindingen per seconde, ongeveer 28.000 kortstondige poorten) is de kans per verbinding ongeveer `TIME_WAIT × 0,5 / 28.000`:
  - bij MSL 60.000 is dat 0,2 %, één keer per paar honderd verbindingen. Dat past bij de 1 op 644 cycli uit de vorige ronde;
  - bij MSL 5.000 is het 0,02 %;
  - bij MSL 2.000 is het 0,007 %.
- **Oude, vertraagde segmenten zijn in alle varianten onschadelijk.** ESP-IDF gebruikt de standaard-ISN-hook (`CONFIG_LWIP_HOOK_TCP_ISN_DEFAULT`, beginvolgnummers volgens RFC 6528). Een oud segment valt daardoor buiten het venster van de nieuwe verbinding. In een wifi-LAN zijn vertragingen van meer dan 4 s bovendien niet aannemelijk.

### Gevolgen voor de hele TCP-stack

`TCP_MSL` bepaalt in lwIP alleen hoe lang TIME_WAIT en LAST_ACK duren (2 × MSL), voor elke TCP-verbinding van het apparaat.

| Gebruik | Gevolg van een kortere MSL |
| --- | --- |
| Webinterface (poort 80; het apparaat sluit eerst) | Het doel: kortere TIME_WAIT, minder haperen bij poorthergebruik. |
| HAP (51826; het apparaat sluit bij intrekken en LRU) | Zelfde voordeel; de sessiefix staat daar los van. |
| HTTPS-beheer (443) | Browsers sluiten meestal zelf; nauwelijks effect. |
| OTA- en updateclient (apparaat als client) | lwIP kiest lokale poorten oplopend en slaat bezette poorten (ook TIME_WAIT) over. Geen botsing; TLS-download onder netem geslaagd. |
| LAST_ACK | Een verloren laatste ACK ruimt de PCB eerder op. Onschadelijk. |
| Matter en mDNS | UDP, niet geraakt. |
| PCB-pool (16 actief) | TIME_WAIT-PCB's komen sneller vrij. lwIP ruimt ze bij krapte toch al op. |

### Alternatieven in het verbindingsbeheer

| Alternatief | Waarom niet |
| --- | --- |
| De client laten sluiten (HTTP keep-alive) | Arduino's WebServer stuurt altijd `Connection: close` en sluit zelf. Vereist een wijziging aan de Arduino-SDK. |
| Een RST in TIME_WAIT accepteren, zoals Linux standaard doet | Een wijziging in lwIP; RFC 1337 waarschuwt ervoor (TIME-WAIT assassination). |
| Afsluiten met RST (SO_LINGER 0) | Kan een nog niet bevestigd antwoord afkappen. |

### Advies

Voor een latere productiebeslissing is **MSL 5.000 (TIME_WAIT 10 s) de minst agressieve waarde die de time-outs wegneemt**. Elke hapering blijft dan onder 15 s, met verder dezelfde nul fouten als 2.000. MSL 2.000 houdt haperingen onder 5 s.

Beide waarden zijn in dit model even betrouwbaar; het verschil zit alleen in de duur van een zeldzame hapering. De onderzoeksbuilds blijven op 2.000, zodat alle metingen van deze ronde vergelijkbaar zijn met de vorige.


## 6. HTTPS-beheerboot

### Drie toestanden

| Toestand | Wat draait | Hoe je erin komt | Hoe je eruit gaat |
| --- | --- | --- | --- |
| Normaal Combined | Matter, HAP en de gewone HTTP-interface | Elke start zonder geldig verzoek | — |
| Beheerboot | HAP, HTTPS op poort 443 en de gewone HTTP-interface. Matter is uit. | Het owner-verzoek, daarna een software-herstart | Altijd naar normaal (zie onder) |
| OTA-onderhoudsboot | Bestaand, ongewijzigd | Bestaand | Bestaand |

Beheerboot en onderhoudsboot sluiten elkaar uit. Het verzoek wordt geweigerd in een onderhoudsboot, een proefboot, tijdens een update, bij een geplande herstart en tijdens een RF-transactie.

### Aanvragen en afdwingen

- **Aanvragen.** `POST /api/native-probe/admin-boot {}` op de gewone interface vraagt de beheerboot aan. Dezelfde bewaking als elke HAP-mutatie: eigenaarssessie, CSRF-token, eigen Origin, wifi verbonden, geen update of proefboot.
- **Eenmalig verzoek.** Het verzoek is één vlag in RTC-geheugen ([admin_rtc.cpp](orcon_admin/admin_rtc.cpp)). Die geldt alleen na een software-herstart en wordt bij de eerste lezing gewist. Dit is hetzelfde mechanisme als de bestaande onderhoudsboot.
- **Nooit blijvend.** Na een crash, watchdog-reset, stroomonderbreking of nieuwe herstart volgt dus altijd een normale start. Er staat niets in NVS dat een beheerboot kan afdwingen.
- **Onbevoegden.** Een netwerkclient zonder eigenaarssessie kan de beheerboot niet aanvragen. Een afluisteraar die een HTTP-sessie overneemt, kan hooguit een herstart van maximaal 17 minuten zonder Matter veroorzaken. In de beheerboot kan hij niets zonder het eigenaarssleutelbestand.

### Aanmelden met de eigenaarssleutel, niet met het webwachtwoord

Het wachtwoord van de gewone interface gaat op het thuisnetwerk over HTTP. Wie het afluistert, zou met hetzelfde wachtwoord ook de HTTPS-beheerboot binnenkomen. Dan voegt HTTPS niets toe.

De beheerboot accepteert daarom alleen het bestaande eigenaarssleutelbestand met de wachtwoordzin. Dat bestand en die wachtwoordzin kwamen bij de installatie via het WPA2-setuptoegangspunt. De controle is dezelfde als bij de herstelroute: `ownerkey::decryptPem`, vergelijken met de geregistreerde eigenaarssleutel in `ownerstore`, en de privésleutel direct wissen. De login heeft een eigen wachttijd na mislukte pogingen: 1, 2, 4 … s, maximaal 5 minuten.

### HTTPS-listener ([orcon_admin/admin_https.cpp](orcon_admin/admin_https.cpp))

- **Server.** `esp_https_server`: 3 sockets, een stack van 10 KB (de sleutelcontrole draait in deze taak), certificaat en sleutel uit de TLS-identiteit.
- **Elk verzoek.** `Host` moet `orcon15rf.local` zijn, als bescherming tegen DNS-rebinding.
- **Elke mutatie.** Eigen `Origin`, `Content-Type: application/json`, sessiecookie en CSRF-token.
- **Sessies.** Alleen voor deze boot: een id van 128 bit in een cookie `Secure; HttpOnly; SameSite=Strict`, ongeldig na 5 minuten zonder gebruik.
- **Antwoorden.** `Cache-Control: no-store`, `nosniff`, `no-referrer`, `DENY` en een CSP zonder inline script.
- **Geen HSTS.** HSTS zou ook `http://orcon15rf.local` op poort 80 naar HTTPS dwingen, terwijl HTTPS alleen in deze boot bestaat.
- **Geheimen.** Koppelcode en QR worden na verzending gewist. Wachtwoordzin en sleutelbestand worden ter plekke gedecodeerd en gewist, zonder kopie in een JSON-bibliotheek. Codes, wachtwoordzinnen en sleutels komen niet in logs of diagnose.

### Functies voor de eigenaar, volledig via wifi

| Functie | Route | Uitvoering |
| --- | --- | --- |
| Beheerboot aanvragen | `POST /api/native-probe/admin-boot` | HTTP met eigenaarssessie, daarna herstart |
| HomeKit activeren | `POST /api/admin/homekit/setup` | `provisionLocal` maakt setup-ID, code en verifier op het apparaat; HAP start daarna. Geen export. |
| Koppelvenster openen | `POST /api/admin/homekit/window {"open":true}` | Elke keer een nieuwe code en SRP-verifier, gemaakt op het apparaat en in de HTTPD-taak van HAP geïnstalleerd. Daarna 120 s open, met hooguit 5 pogingen. |
| QR en handmatige code bekijken | antwoord van dezelfde route | `code`, `X-HM://`-payload en een QR als SVG, op het apparaat gemaakt met `espressif__qrcode` |
| HomeKit koppelen | iPhone, Woning-app | De bestaande, met een token beveiligde Pair Setup-poort |
| Koppelvenster sluiten | `{"open":false}` | Sluit ook een lopende Pair Setup (token) |
| Koppelingen bekijken en intrekken | `GET /api/admin/state`, `POST /api/admin/homekit/remove` | SDK-patch, met de effecten van Remove Pairing |
| HomeKit selectief resetten | `POST /api/admin/homekit/reset {"confirm":"HomeKit"}` | Hetzelfde duurzame, aan de eigenaar gebonden verzoek als de bestaande route. Het wissen gebeurt bij de volgende start, voordat HAP opent. |
| Terug naar normaal | `POST /api/admin/exit` | Herstart naar normaal |

PRG en OLED blijven een optionele extra route via de bestaande HTTP-route met PRG-bevestiging. Ze zijn niet nodig.

### Automatisch terug naar normaal ([admin_boot.h](orcon_admin/admin_boot.h), op de host getest)

| Oorzaak | Regel |
| --- | --- |
| Annuleren door de eigenaar | Direct, behalve tijdens een sleutelcontrole of een open koppelvenster |
| Time-out | 5 minuten zonder geauthenticeerde mutatie |
| Verbindingsverlies | 60 s zonder wifi |
| Harde limiet | 15 minuten, bij lopend koppelen hooguit 17 |
| Herstart, crash, stroomonderbreking | Het RTC-verzoek is weg of wordt geweigerd: normale start |

Bij het testen vond ik een fout in `leave()`, die ook in de firmware zou zitten. Leest de looptaak eerst `now` en zet de HTTPS-taak daarna net een nieuwere tijd voor activiteit of verbindingsverlies, dan gaf het unsigned verschil een onderloop. De beheerboot eindigde dan direct na een login. De verschillen zijn nu getekend, met een hosttest voor dit geval.

### Getest in QEMU (`node qemu/test-combined.mjs admin`, definitieve build)

De fixture gebruikt dezelfde componenten als de firmware:
- `orcon_admin` (beheerboot), `orcon_hap` (HAP-adapter) en de SDK-patch;
- de eigen parser van het eigenaarssleutelbestand (`src/owner_key.cpp`), met dezelfde mbedTLS-primitieven als `owner_store.cpp`.

Alleen de eigenaarsopslag (geregistreerde publieke sleutel) en het aanvragen zelf zijn fixture-vervangers.

| Stap | Resultaat |
| --- | --- |
| Aanvraag via de normale interface | 202, RTC-verzoek gezet, software-herstart waargenomen |
| Beheerboot | Matter uit, HAP met bestaande koppeling, HTTPS gestart (17,4–19,1 KB bij start) |
| Vertrouwen | TLS 1.2, servercertificaat onder de apparaat-root. Vreemde root, verkeerde naam en geen root: geweigerd. `bank.example` van dezelfde root: permitted subtree violation. Vingerafdruk op de pagina = vingerafdruk van de root. |
| Login-weigeringen | Verkeerde wachtwoordzin 401 (`retry_s` 1), direct opnieuw 429, ander sleutelbestand 401. Zonder Origin, vreemde Origin, vreemde Host (rebinding) en `text/plain`: allemaal 403. |
| Login met sleutelbestand | 200 in 922 ms (testsleutel met 2.048 PBKDF2-iteraties; het echte bestand gebruikt er 50.000, volgens `owner_key.h` ongeveer 6 s op de ESP32). Cookie `Secure; HttpOnly; SameSite=Strict`. |
| Mutaties | Zonder CSRF-token 401, met vreemde Origin 403. Koppelvenster openen terwijl gekoppeld: 409. |
| Intrekken via HTTPS | 200. De ingetrokken beheerder kan niet meer verbinden (M4: Error 2). |
| Koppelvenster, code en QR | 200 met `no-store`; code, `X-HM://…` en een SVG-QR van 1,7 KB. Koppelen met die code slaagt. Daarna 1 koppeling en venster dicht; opnieuw openen geeft 409. Code niet in de seriële log. |
| Reset met verkeerde bevestiging | 400 |
| Uitloggen | Sessie ongeldig |
| Terug naar normaal | Annuleren, inactiviteit (5 min), harde limiet (15 min met tussentijdse activiteit) en verbindingsverlies (60 s): telkens een normale start, met Matter-subscription en de nieuwe HAP-koppeling intact. Ook na een stroomonderbreking midden in de beheerboot. |

| Geheugen (QEMU) | Vrij | Minimum |
| --- | ---: | ---: |
| Normaal, vóór de aanvraag | 134.500 B | 122.112 B |
| Beheerboot in rust | 141.652 B | 141.248 B |
| Tijdens de sleutelcontrole | 130.856 B | 123.376 B |
| Tijdens gelijktijdige HAP Pair Setup en HTTPS | 126.600 B | **120.200 B** |
| Stack van de HTTPS-taak na login | 6.124 B vrij van 10.240 B | — |

**Niet in QEMU te testen:**

- De doorstart na de software-herstart zelf. QEMU zet een oude timer-interrupt niet terug, waardoor elke `esp_restart()` in `esp_timer_init` vastloopt in een paniek-lus. De runner start daarom de boot na de aanvraag als verse emulator met een eenmalige fixturemodus. Het RTC-mechanisme is gelijk aan dat van de onderhoudsboot.
- De herstart vanuit de beheerboot, om dezelfde reden.
- Het eigenaarsverzoek met sessie en CSRF-token. De fixture vervangt die route; de firmware gebruikt de bestaande `allowHapMutation`.
- Echte wifi.

De firmwarekoppeling ([integrations.cpp](integrations.cpp)) compileert in de Combined-build (hoofdstuk 9).



## 7. Certificaatvertrouwen

### Wordt de naambeperking afgedwongen?

[trust/check.sh](trust/check.sh) maakt een root met het apparaatprofiel:

- P-256;
- `nameConstraints` critical: alleen `DNS:orcon15rf.local` toegestaan, alle IPv4- en IPv6-adressen uitgesloten.

Met die root ondertekent het script een certificaat voor `orcon15rf.local` en een voor `bank.example`. Een controleroot zonder beperking ondertekent dezelfde twee. Daarna test het script vier lokale engines met de root als enige vertrouwde anker, zoals na installatie door de eigenaar. Node en curl doen een echte TLS-verbinding met `openssl s_server`.

| Engine | `orcon15rf.local` | `bank.example` van de apparaat-root | `bank.example` van de controleroot |
| --- | --- | --- | --- |
| Apple Security.framework, macOS 27.2 (Safari, URLSession) | geaccepteerd | **geweigerd** [NameConstraints] | geaccepteerd |
| OpenSSL 4.1.0 | OK | **geweigerd**: permitted subtree violation | OK |
| Node 24 (OpenSSL 3.5.4), TLS-verbinding | geaccepteerd | **geweigerd** | geaccepteerd |
| curl met LibreSSL 3.3.6, TLS-verbinding | geaccepteerd | **geweigerd** (curl 60) | geaccepteerd |

De root en het `bank.example`-certificaat die het apparaat zelf maakte (mbedTLS x509write, in de QEMU-beheerboot) zijn met dezelfde engines gecontroleerd:

- Apple Security.framework: geweigerd [NameConstraints];
- OpenSSL: geweigerd, permitted subtree violation;
- Node: verifieert het servercertificaat van het apparaat via die root, over TLS 1.2.

mbedTLS 3.6 op het apparaat kan een certificaat met kritieke `nameConstraints` zelf niet parsen. Dat speelt geen rol, want het apparaat controleert nooit een keten tegen de eigen root. Wel moest de vingerafdruk daarom over de ruwe DER worden berekend (gevonden in de regressietest).

Andere platforms kon ik hier niet testen:

| Platform | Stand | Bron |
| --- | --- | --- |
| iOS en iPadOS | Zelfde Security-framework als macOS, maar **niet getest** | Echte iPhone nodig. |
| Chrome en Edge op Windows, macOS en Linux | Afgedwongen: Edge sinds versie 112, sinds versie 128 altijd en niet meer uit te zetten | [Microsoft Edge-documentatie](https://learn.microsoft.com/en-my/deployEdge/microsoft-edge-policies/enforcelocalanchorconstraintsenabled); Chrome deelt de Chromium-verificatie. Niet zelf getest. |
| Firefox | **Niet getest** | — |
| Android (systeem, WebView, apps) | **Onbekend**. RFC 5280 maakt beperkingen in een trust anchor optioneel, en ik vond geen bron dat Android ze toepast. | — |
| Windows CryptoAPI buiten de browser | **Onbekend**. Geen gezaghebbende bron gevonden. | — |

**Conclusie: de naambeperking is niet voor alle vier de gevraagde platforms aantoonbaar.** Voor macOS is ze aangetoond. iOS gebruikt vermoedelijk hetzelfde, maar dat is niet getest. Voor Android en Windows-apps buiten de browser is ze onbekend. Volgens de opdracht volgt daarom een veiliger ontwerp, dat niet van die afdwinging afhangt.

### Veiliger ontwerp: een root die maar één keer tekent

[orcon_admin/tls_identity.cpp](orcon_admin/tls_identity.cpp) maakt per apparaat in één stap:

- een P-256-rootsleutel;
- een servercertificaat voor `orcon15rf.local`.

Daarna wordt de rootsleutel vrijgegeven. Hij wordt nooit opgeslagen of verzonden. In NVS staan alleen het publieke rootcertificaat, het servercertificaat en de serversleutel.

- **Wat de eigenaar installeert, kan niets anders bevestigen.** Een geïnstalleerde Orcon-root kan geen certificaat voor een andere site laten vertrouwen. De enige sleutel die dat kon, bestaat niet meer. Dat geldt ook op een client die de naambeperking negeert, en ook als iemand de flash uitleest (er is geen flashversleuteling).
- **Wat een flashdump wel oplevert:** de serversleutel. Daarmee kun je alleen dit ene apparaat nabootsen, dat je dan al fysiek in handen hebt.
- **De naambeperking blijft** als extra laag op platforms die haar afdwingen.

De volgende punten volgen uit het ontwerp:

- **Unieke CA per apparaat.** Elke identiteit heeft een eigen rootsleutel, en de rootnaam krijgt een willekeurig label ("Orcon apparaat-root 3F2A9C"). Het besturingssysteem toont dus te onderscheiden roots.
- **Geldigheid.** 824 dagen, binnen Apple's grens van 825 dagen voor TLS-servercertificaten. De klok van het apparaat telt als die gezet is, anders de builddatum.
- **Algoritmelabel.** De identiteit slaat `p256-ecdsa-sha256/1` op. Een onbekend label wordt geweigerd en opnieuw uitgegeven (zie hoofdstuk 11).
- **Gebonden aan de eigenaar.** De identiteit hoort bij de huidige eigenaarsinschrijving (dezelfde binding als de HAP-opslag). Na eigendomsoverdracht of fabrieksreset ontstaat dus een nieuwe identiteit.
- **Vernieuwen.** Dat kan niet onder dezelfde root, want die sleutel bestaat niet meer. De nieuwe root gaat via het nog vertrouwde oude HTTPS-kanaal, na een login met de eigenaarssleutel. Ontwerp, niet geïmplementeerd: de knop "Vertrouwen vernieuwen" ontbreekt nog.
- **Oud vertrouwen verwijderen.** Een vergeten oude root is onschadelijk, want er bestaat geen sleutel meer die ermee tekent. De pagina wijst toch de verwijderplek per platform aan:
  - iOS: Instellingen › Algemeen › VPN en apparaatbeheer;
  - macOS: Sleutelhangertoegang;
  - Android: Instellingen › Beveiliging › Gebruikersgegevens;
  - Windows: `certmgr.msc` › Vertrouwde basiscertificeringsinstanties.

### Eerste uitwisseling en apparaatidentiteit

De root gaat alleen over een kanaal waarop hij niet ongemerkt vervangen kan worden. Dat is het WPA2-setuptoegangspunt van de installatiewizard; het wachtwoord staat alleen op het OLED. Daarvoor is `GET /api/native-probe/tls-root` toegevoegd: alleen bereikbaar via dat toegangspunt (`net::fromSetupAp()`), met de SHA-256-vingerafdruk in een header. Op het thuisnetwerk weigert de route met 403.

De eigenaar controleert de identiteit op twee manieren:

- de browser controleert bij elke verbinding de keten zelf;
- bij installatie kan de eigenaar de vingerafdruk vergelijken met wat het besturingssysteem toont (iOS-profiel, Sleutelhangertoegang).

### Migratie voor bestaande gebruikers

Bestaande gebruikers zijn al gekoppeld en zitten op het thuisnetwerk. Hun route, zonder fabrieksreset, USB of verlies van koppelingen:

1. Aanmelden in de gewone webinterface.
2. "Vertrouwen inrichten" kiezen. Het apparaat zet tijdelijk het WPA2-setuptoegangspunt aan; het wachtwoord staat op het OLED.
3. Met de telefoon verbinden en de root downloaden en installeren.
4. Terug naar het thuisnetwerk.

Koppelingen, wifi, RF en eigenaarssleutel blijven onaangeroerd.

**Status:** de rootroute en de beheerboot zijn geïmplementeerd. Het tijdelijk naast de thuisverbinding openen van het toegangspunt (AP+STA in `net.cpp`, productiecode) is ontworpen maar niet gebouwd; dat kan alleen fysiek gevalideerd worden.

## 8. iPhone-proef

- **Wizard vereenvoudigd (eigenaarsbesluit 2026-12-05).** De functionele proef volgt nu de afstandsbediening:
  - de vijf standen afzonderlijk, met wederzijdse uitsluiting;
  - de actieve stand opnieuw kiezen;
  - een stand vanuit het lab, gevolgd door Woning;
  - naam en koppeling na een herstart.

  Siri, kamerbediening, scènes en automatiseringen zijn optionele veiligheidstests, geen Orcon-functie. Een stap telt pas met de bevestiging van de eigenaar. Werkwijze: [DRY-RUN.md §3](DRY-RUN.md#3-resterende-iphone-proef). Labtests: `npm test` 12/12.
- **Export.** De eerdere achtstapsexport heeft geen bevestigingen. Die geldt niet als bewijs voor Siri, scènes of automatiseringen.
- **RF-blokkade blijft.** Een geslaagde iPhone-proef laat zien wat Woning en Siri versturen, niet dat de bedoeling van de gebruiker betrouwbaar herkenbaar is.

## 9. Regressies

**Definitieve fixturebuild:** `296d1fb4…`, sha256 van `orcon_qemu_memtest.bin`. Configuratie:

| Laag | Instelling |
| --- | --- |
| Webtimeout | MSL 2.000 (`web.defaults`) |
| Geheugen | M1 (HAP-HTTPD 9.216 B), M2 (geen heapmonitor), M3 (`CONFIG_USE_MINIMAL_MDNS=n`) |
| HAP-SDK | `hap-sdk.patch` |
| Beheerboot | HTTPS-server ingebouwd, start alleen in de beheerboot |

De regressies storage, onderhoudsboot, proefboot met bèta 2 en de volledige regressie liepen op build `b5aa4a4a…`. Die verschilt alleen in twee codepaden die uitsluitend in de beheerboot draaien (vingerafdruk en de plek van `adminLoop`).

| Regressie | Resultaat |
| --- | --- |
| `revoke` (HAP-sessiefix, eigen koppelvenster, LRU, stack-stress) | 0 problemen |
| `admin` (beheerboot, vertrouwen, terugkeerpaden) | geslaagd |
| `mdns` (M3, HAP-Bonjour, Matter-discovery, IPv4 en IPv6) | geslaagd; timertaak bij de `tOpHrs`-schrijfactie 576 B vrij |
| `storage` (opnieuw inschakelen, andere eigenaar, beschadigde pagina, gescheurde index, HAP-reset en opnieuw koppelen) | geslaagd |
| `maintenance` (onderhoudsboot) | TLS-minimum **157.748 B** (vorige ronde 155.072), na het flashen 153.340 B (150.680). Afgekapt (x) ESP_FAIL, beschadigd (b) INVALID_CRC, geldig (w) ESP_OK, telkens met de bootpartitie ongewijzigd. Stroomonderbreking: app0 hersteld. Ventilatiestand ongewijzigd (unit 4, commits 0). |
| `trial` met bèta 2 | proefboot en terugval naar app0, met behoud van de HAP- en Matter-koppelingen |
| `trial` met het nieuwe Combined-firmware-image (1.948.048 B, `266aee98…`) | proefboot en terugval naar app0, met behoud van de HAP- en Matter-koppelingen. Een eerste poging gaf per vergissing de QEMU-fixture-app mee; die draait in QEMU gewoon door, zodat er geen terugval kwam. |
| `all` (volledige regressie) | geslaagd; TLS-download met beide integraties actief: minimum **100.744 B** (vorige ronde 98.752) |
| `msl` (vier MSL-waarden) | 0 fouten (hoofdstuk 5) |
| Hosttests (`test_selection.cpp`: selectie, koppelvenster, beheerbootregels) | geslaagd |
| `test/run_host_tests.sh` (productie-hosttests) en `tools/test_ab_transition.py` | geslaagd; A/B-overgang 8 controles, 0 fouten |
| Virtueel lab (`npm test`) | 11/11 |
| `tools/test_tx_poc_safety.py` | 285× PASS, 0 FAIL |
| `tools/check_privacy.py` | OK, 318 bestanden. `224.0.0.251` (mDNS-multicastgroep, RFC 6762) als protocolconstante toegevoegd aan de allowlist. |
| Firmwarebuild `native/build.sh combined` en `tools/check_elf_tx.py` | Geslaagd. 1.948.048 B, was 1.922.512 B: +25,5 KB voor HTTPS-server, beheerboot, QR-generator en patch. Vrij in het app-slot van 3.342.336 B: 1.394.288 B. Statische DRAM 119.056 B. `check_elf_tx` (dry-run): alleen `DryRunBackend` als zendbackend, `radio::sendFrame` niet gelinkt, ELF TX reachability OK. De eerste poging faalde op twee compileerfouten in de nieuwe koppelcode (include en declaratievolgorde); die zijn hersteld. |

## 10. GO/NO-GO

| Onderwerp | Status | Bewijs | Resterend |
| --- | --- | --- | --- |
| HAP: uitgestelde sluiting raakt een nieuwe verbinding | **GO virtueel** | Ongepatcht deterministisch 10/10 gereproduceerd; gepatcht 0/20 plus 3 LRU-rondes | Echte iPhones en hubs (fysiek) |
| Intrekken: geen toegang meer | **GO virtueel** | 470 op de oude verbinding, M4-weigering bij een nieuwe, open verbinding gesloten | Idem |
| Eigen koppelvenster (token in plaats van socketnummer) | **GO virtueel** | 2/2 ongepatcht fout, gepatcht 0/2 | — |
| Volle HAP-tabel | **GO virtueel**, gedragswijziging | Veilige LRU; 7 in plaats van 8 gelijktijdige controllers | Beoordelen in een huis met veel Apple-apparaten |
| HAP-Bonjour (koppelen vindbaar) | **GO virtueel** (fout gevonden en hersteld) | mDNS-test: `sf=1` in het venster, `sf=0` daarna, verborgen erbuiten | iPhone moet het accessoire via QR vinden (fysiek) |
| M3: één responder met `orcon15rf.local` | **GO virtueel** | mDNS-test IPv4 en IPv6, commissioning, operationele discovery, duurtests | Echte wifi, iOS-, macOS- en Android-resolvers, DHCP-wissel |
| Heap-screeningsgrens 108.000 / 48.000 B | **GO virtueel**, krap | 60 min: 111.988 B; 4 uur: 110.084 B (marge 2,08 KB); grootste blok 110.592 B | Hardware buffert anders |
| Optimalisatiedoel 116.192 B | **NO-GO** | 4,2–6,1 KB tekort zonder grenzen of diagnose te verlagen | Besluit eigenaar (hieronder) |
| Heapdaling | **GO virtueel** | 60 min +0,2 KB/uur; 4 uur −20 B/uur, uurmedianen vlak | — |
| Stackmarge HAP-HTTPD (M1) | **GO virtueel** | 2,8 KB, ook onder stress | Hardware-meting via de diagnose |
| Stackmarge timertaak | **Open** | 480–544 B vrij bij CHIP's uurlijkse NVS-schrijfactie | Besluit 2 |
| Stackmarge telemetrie | **GO virtueel, aandacht** | 564 B, vast pad | Hardware-meting via de diagnose |
| TIME_WAIT | **GO virtueel** (alleen onderzoeksbuilds) | Vier MSL-waarden: 0 fouten; haperduur 120 s / 30 s / 10 s / 4 s | Productiebesluit: advies 5.000 |
| HTTPS-beheerboot | **GO virtueel** | Volledige owner-route, alle terugkeerpaden, eigenaarssleutel-login, minimum 120,2 KB tijdens koppelen | Doorstart na herstart en echte wifi alleen fysiek |
| Certificaatvertrouwen | **GO virtueel** met het eenmalig tekenende rootontwerp | Naambeperking op 4 lokale engines afgedwongen; voor Android en Windows-apps niet aantoonbaar, daarom niet nodig gemaakt | Installatie per platform (iOS-profiel, Android, Windows, macOS-sleutelhanger) |
| Migratie bestaande gebruikers | **Ontwerp** | Rootroute via het setuptoegangspunt gebouwd | AP+STA in `net.cpp` (productiecode) |
| OTA-onderhoud, opslag, proefboot, eigendom | **GO virtueel** | Alle regressies geslaagd, minima hoger dan in de vorige ronde | Ondertekende OTA via wifi (fysiek) |
| RF-veiligheid | **GO** | `check_elf_tx` OK, `test_tx_poc_safety` 285× PASS | — |
| iPhone-proef | **Open** | Wizard vereenvoudigd tot de vijf standen | Uitvoering en bevestigde export door de eigenaar |
| HomeKit-RF-aansturing | **Geblokkeerd** | Ongewijzigd | Productiebesluit na de iPhone-proef |
| OTA-kandidaat | **Niet voorbereid** | Geen toestemming | — |

### Alleen op de fysieke Heltec te valideren

- Heap en buffers onder wifi, en de werkelijke `timer_stack_free` en `telemetry_stack_free` via de diagnose.
- De doorstart in de beheerboot na `esp_restart()`, en terug, omdat QEMU de software-reset niet kan volgen.
- M3 met echte resolvers en een DHCP-adreswissel. HAP-Bonjour en koppelen met een echte iPhone via QR.
- Root-installatie en naamcontrole op iOS, Android en Windows. Het tijdelijke setuptoegangspunt voor bestaande gebruikers.
- TIME_WAIT met echte clients. Een ondertekende OTA met proefboot via wifi.
- Apple Woning en Siri (iPhone-proef).

### Eerstvolgende besluiten voor een eerste fysieke dry-run OTA-kandidaat

1. **Optimalisatiedoel.** Accepteren dat de screeningsgrens van 108.000 B gehaald wordt (2–4 KB marge), maar het doel van 116.192 B niet? Of verder zoeken met een van de genoemde ingrepen die een grens of diagnose verlagen?
2. **Timertaak.** Advies: in de Combined-laag `CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH` van 2.048 naar 2.560 B. Dat kost 512 B heap. Het is een veiligheidsmarge voor het uurlijkse NVS-pad, totdat de hardwarewaarde bekend is.
3. **MSL voor productie.** Advies: 5.000.
4. **De iPhone-proef** en de export.
5. **Daarna pas, en afzonderlijk:** toestemming voor het voorbereiden en ondertekenen van een dry-run-kandidaat.


## 11. Roadmap: crypto-agility en post-quantumcryptografie

**PQC is in deze ronde nadrukkelijk niet geïmplementeerd.** Er is geen SDK-migratie gedaan, en de huidige Combined-firmware krijgt geen nieuwe afhankelijkheid of blokkade. Espressif's ESP-PQC (X25519MLKEM768 en ML-DSA-65) vereist ESP-IDF 6.0 of hoger. De gepinde basis is ESP-IDF 5.5.5 met ESP-Matter release-v1.6.

Waar de cryptografie nu zit, en hoe elk onderdeel later uit te breiden is:

| Onderdeel | Nu | Uitbreidingspunt |
| --- | --- | --- |
| TLS van de beheerboot | `esp_https_server`/esp-tls, TLS 1.2, ECDHE-ECDSA | Configuratie van esp-tls. TLS 1.3 met hybride X25519MLKEM768 zodra ESP-IDF 6 en ESP-PQC zijn overgenomen. De routes, sessies en het beheerbootmodel veranderen niet. |
| Apparaatcertificaat | ECDSA P-256, label `p256-ecdsa-sha256/1` in NVS | Een nieuw label met een eigen tak in `issue()`. `load()` weigert onbekende labels, waarna de identiteit opnieuw uitgegeven en via het oude kanaal vernieuwd wordt. |
| Eigenaarslogin | Versleuteld PKCS#8-sleutelbestand, ECDSA P-256, gecontroleerd op het apparaat | Een nieuw sleuteltype als extra tak in `ownerkey::decryptPem`. Aanbevolen eerder, onafhankelijk van PQC: het bewijs in de browser leveren (WebCrypto ondertekent een challenge), zodat sleutelbestand en wachtwoordzin het netwerk niet meer passeren. Dan heeft een opname van vandaag ook later geen waarde meer. |
| Firmwarebundels `.orconfw` | ECDSA P-256 over SHA-256 van het manifest | Eerst een algoritmeveld en meerdere handtekeningen in het manifest toestaan (ECDSA en ML-DSA naast elkaar). Daarna, in een volgende release, de nieuwe sleutel vereisen. Nooit in één stap, want oudere apparaten moeten de overgangsbundel nog kunnen controleren. |
| HomeKit (HAP) en Matter | Ed25519/X25519/SRP en P-256, door de protocollen voorgeschreven | Volgt Apple en de CSA. Geen Orcon-keuze. |

Volgorde voor later:

1. Hybride sleuteluitwisseling, omdat die beschermt tegen "nu opnemen, later ontcijferen".
2. Apparaatcertificaten en firmwarehandtekeningen, wanneer browsers en tooling ML-DSA ondersteunen. Dat is bij adoptie opnieuw te controleren.

## Reproduceren

```bash
export ORCON_HAP_SDK=<schone checkout van 3b1229f> ORCON_HAP_CLIENT=<map met hap-controller 0.10.2>
q=experiments/apple-home-ux/native/qemu
$q/build-combined.sh                              # past hap-sdk.patch toe op een kopie in de container
node $q/test-combined.mjs revoke                  # HAP-sessiefix, koppelvenster, LRU, stack-stress
node $q/test-combined.mjs mdns                    # M3, Bonjour, Matter-discovery, timertaak (T)
node $q/test-combined.mjs admin                   # HTTPS-beheerboot en terugkeerpaden
ORCON_COMBINED_EXTRA_DEFAULTS=experiments/apple-home-ux/native/qemu/variants/msl-5000.defaults $q/build-combined.sh
node $q/test-combined.mjs msl                     # TIME_WAIT-vergelijking voor de gebouwde MSL
ORCON_SOAK_PROFILE=extended ORCON_SOAK_MS=14400000 node $q/test-combined.mjs soak
experiments/apple-home-ux/native/trust/check.sh <werkmap>   # Name Constraints op vier lokale engines
c++ -std=c++17 -Wall -Wextra -Werror experiments/apple-home-ux/native/test_selection.cpp -o /tmp/s && /tmp/s
```

Voor de ongepatchte vergelijking: dezelfde runner op `98c1927`, met alleen de fixture-wrap `httpd_queue_work` (`q`/`Q`) toegevoegd.
