# Combined: preflight en plan voor de eerste fysieke dry-run

De virtuele fase is afgerond ([RUNTIME-HARDENING-2.md](RUNTIME-HARDENING-2.md)). Dit document bevat alleen:

1. de definitieve preflight;
2. het fysieke testplan;
3. de instructie voor de resterende iPhone-proef.

**Stand 6 december 2026.** De eerste kandidaat staat klaar: `v1.1.0-beta.3-alpha.1`, een proefboot-only dry-run die zichzelf nooit kan bevestigen en altijd terugkeert naar bèta 2. Installatie, automatische terugval, preflight en acceptatietest staan in [`../release/README.md`](../release/README.md). Fase 1 hieronder is daardoor vervangen; fase 2 blijft het plan voor later, met apart akkoord.

## 1. Definitieve preflight

| Controle | Stand |
| --- | --- |
| Configuratie (onderzoeksprofiel) | M1, M2, M3, `orcon15rf.local`, HAP-SDK-patch, HTTPS-beheerboot, OTA-onderhoudsboot. Nieuw: MSL 5.000 (`web.defaults`) en timertaak 2.560 B (`memory.defaults`). `idf/config` en bèta 2 zijn ongewijzigd. |
| Mislukte `httpd_queue_work` in de HAP-patch | Afgevangen. Een mislukte `httpd_queue_work` telt mee in `hap_close_queue_failures` (diagnose). Vanuit de HTTPD-taak sluit de verbinding direct. Vanuit een andere taak wordt de sluiting genoteerd en bij de volgende HTTPD-gebeurtenis uitgevoerd, met hetzelfde generatietoken, zodat nooit een hergebruikte socket wordt gesloten. In QEMU met een geforceerde fout zijn beide paden gesloten, de teller staat op 2 en de gastlezing werkt. |
| Gerichte regressie op deze configuratie | Geslaagd in QEMU, fixture `46a9f22b…`. In geen enkele run zijn er `alloc_failures`. **revoke:** 0 problemen, en de HAP-HTTPD-stack heeft 2.932 B vrij. **mdns:** `orcon15rf.local`, HAP-Bonjour en Matter via IPv4 en IPv6. De timertaak heeft bij CHIP's uurlijkse NVS-schrijfactie 1.056 B vrij; bij 2.048 B was dat 576 B. **admin:** de beheerboot keert in alle vijf afloopgevallen terug naar normaal. **msl:** 93 cycli en 5 bursts zonder fouten. Minimum 97.184 B onder TLS en netem (vorige ronde 94.128 B). **maintenance:** x, b en w zijn correct en de stroomonderbreking is hersteld. **trial:** het Combined-image valt terug naar app0 en houdt de HAP- en Matter-koppelingen. **Soak van 15 min:** 630 cycli zonder fouten. Minimum 113.536 B (grens 108.000 B), grootste blok 110.592 B (grens 48.000 B), trend −296 B/u. `npm test` 12/12 en `check_privacy` OK. De 4-uurstest is niet herhaald. |
| Firmware | `native/build.sh combined` met deze configuratie: 1.948.352 B (`78bc1df7…`). Vrij in het app-slot van 3.342.336 B: 1.393.984 B. Alleen lokaal gebouwd, niet ondertekend en niet geïnstalleerd. Een kandidaat wordt pas na akkoord gebouwd en ondertekend (fase 1, stap 1). |
| Geen RF | `ORCON_NATIVE_PROBE` dwingt bij het compileren `RX_ONLY=1` af en schakelt alle zendpaden uit (`#error` anders). `check_elf_tx` op deze build: alleen `DryRunBackend`, `radio::sendFrame` niet gelinkt, ELF TX reachability OK. |
| Bevestigen pas na de controles | De proefboot wordt alleen bevestigd als alles hieronder klopt. Anders keert bèta 2 na 300 s vanzelf terug. |
| Terugweg na bevestiging | Probe-builds zijn verplicht release 0. Bèta 2 blijft daardoor via een ondertekende OTA installeerbaar (geen `older-release`). Enige uitzondering: een proefboot-only build (`ORCON_TRIAL_ONLY`), die nooit bevestigd raakt. |
| Vertrouwensroute vóór echte eigenaarsgeheimen | PRG-menu › Herstelmodus start 15 minuten alleen het WPA2-setup-toegangspunt (wachtwoord op het OLED) en wist niets. De root staat alleen daar: `GET /api/native-probe/tls-root`. |

**Voorwaarden voor bevestigen** (`ota_signed.cpp` plus `integration_probe::otaConfirmReady`). De proefboot wordt na 60 s pas bevestigd als:

- wifi verbonden is;
- de RF-ontvanger draait;
- een eigenaarssleutel geregistreerd is;
- Matter draait (als ingeschakeld);
- HAP draait (als ingeschakeld);
- vrije heap en grootste blok boven de OTA-ondergrens liggen, zodat het image daarna nog zelf een OTA kan ontvangen.

Is dat na 300 s niet zo, dan volgt terugval naar bèta 2. Dat geldt ook bij een herstart of crash in de proefboot, en bij een loop die 20 s niet meer reageert (watchdog). Een kandidaat zonder wifi valt dus vanzelf terug.

## 2. Fysiek testplan

Vooraf, zonder iets aan de Heltec te veranderen:

- de diagnose-export van bèta 2 bewaren;
- de bèta 2-bundel (`.orconfw`) en het eigenaarssleutelbestand met wachtwoordzin klaarleggen;
- de Matter-koppeling in de echte woning noteren.

### Fase 1: alleen installeren en terugvallen (vervangen)

Vervangen door de proefboot-only kandidaat in [`../release/README.md`](../release/README.md), §§ 6–8. Er is geen `POST /api/ota/hold` meer nodig: de kandidaat houdt zichzelf vanaf de start tegen, kan niet bevestigen (gelinkte weigeringen) en heeft een hardwarelimiet van ongeveer 360 s.

Het eerdere stappenplan zou niet hebben gewerkt. Bèta 2 weigert elk probe-image als `control-matter` (geen zendcode: `image-not-control-matter`). Een board-gebonden bundel kan de OTA-pagina niet verwerken, omdat die geen nonce aanvraagt.

### Fase 2: bevestigde dry-run (alleen als fase 1 schoon was)

1. **Opnieuw installeren**, zonder hold. Laat de kandidaat zichzelf bevestigen. De eerste start draait alleen Matter: de integratie-instelling bestaat nog niet en staat standaard op Matter.
2. **Basismeting:** 30 minuten de diagnose volgen, zonder fouten of mislukte allocaties.
3. **HomeKit inschakelen:** op `/native-probe` "Apple HomeKit" aanzetten en herstarten (het image is bevestigd, dus geen terugval). Dan "Koppeling voorbereiden" en weer herstarten.
4. **Koppelen zonder eigenaarsgeheimen.** "Koppelvenster aanvragen", PRG kort indrukken, en de code van het OLED in Woning invoeren, in de testwoning. Controleert koppelen via Bonjour.
5. **Vertrouwen inrichten.**
   - PRG-menu › Herstelmodus;
   - met de iPhone en de Mac verbinden met het setup-toegangspunt;
   - `http://192.168.4.1/api/native-probe/tls-root` downloaden;
   - de vingerafdruk (header `X-Orcon-Root-SHA256`) vergelijken met wat het besturingssysteem toont;
   - de root installeren en vertrouwen: iOS via Instellingen › Algemeen › Info › Certificaatvertrouwen, macOS via Sleutelhangertoegang › "Altijd vertrouwen";
   - herstarten of de 15 minuten laten verlopen.
6. **Beheerboot.**
   - "Beveiligd beheer (HTTPS) starten";
   - `https://orcon15rf.local/` openen. Een certificaatwaarschuwing betekent stoppen, nooit doorklikken;
   - aanmelden met het eigenaarssleutelbestand (ongeveer 6 s);
   - een testcontroller intrekken, het koppelvenster openen, de QR scannen, het venster sluiten;
   - "Terug naar normaal" kiezen;
   - een tweede keer laten verlopen op inactiviteit.
7. **Duur.** 24 uur in gebruik laten met Woning en de webpagina. Diagnose om de paar uur exporteren.
8. **Terug naar bèta 2.** Installeer de bèta 2-bundel via de OTA-pagina. Controleer Matter, wifi, RF-profielen en eigenaar. Verwijder het HomeKit-testaccessoire uit de testwoning.

### Afbreken: direct terug naar bèta 2

Stop en installeer bèta 2 bij:

- een herstart- of crashlus (in de proefboot gaat dat vanzelf);
- `alloc_failures` > 0;
- `timer_stack_free` of `telemetry_stack_free` onder 256 B;
- `minimum` onder 60.000 B;
- verlies van de Matter-koppeling of van eigenaarsgegevens;
- elke aanwijzing van RF-uitzending.

### Tijdelijk niet beschikbaar tijdens de dry-run

| Onderdeel | Gevolg |
| --- | --- |
| RF-bediening | Geen enkele uitzending. Stand-, timer- en koppelopdrachten via web, Matter, Woning, HomeKit en Siri bereiken de ventilatie niet. De ontvanger blijft werken en de afstandsbediening van Orcon zelf ook. |
| Webinterface | RF-bediening en het koppelen of leren van een ventilator werken niet (dry-run-backend). Instellingen, eigenaar, OTA, diagnose en `/native-probe` werken wel. |
| Matter (echte woning) | De koppeling blijft. Opdrachten worden aangenomen maar veranderen niets; de tegel volgt de werkelijke stand en springt terug. Scènes en automatiseringen sturen de ventilatie niet. Matter staat uit tijdens de beheerboot (hooguit 17 min) en de onderhoudsboot (hooguit 10 min). |
| HomeKit | Een apart nieuw accessoire, alleen in de testwoning. Opdrachten zijn gesimuleerd. |
| Na terugkeer naar bèta 2 | De HAP-koppelingen blijven in hun eigen opslag maar zijn ongebruikt. Het accessoire toont "Geen reactie" totdat het verwijderd wordt. |

## 3. Resterende iPhone-proef

Doel: de bestaande Orcon-afstandsbediening zo goed mogelijk nabootsen in Woning, met vijf standen waarvan er steeds één actief is. De proef gebruikt alleen het virtuele lab en de testwoning. De fysieke Heltec en de echte woning doen niet mee.

Het lab draait op de Mac mini op wifi-interface `en1`. Moet het opnieuw:

```bash
cd experiments/apple-home-ux/virtual
ORCON_LAB_HAP_BIND=en1 npm start -- composed
```

1. Open http://127.0.0.1:8765 op de Mac mini. Start **Outlet + ConfiguredName** en koppel het met de QR in de **testwoning**.
2. Open de sectie **iPhone-proef · Orcon-afstandsbediening in Woning**. Per stap:
   - klik op **Start stap N**;
   - voer de handeling uit;
   - bevestig met **Uitgevoerd · klopt**, **Uitgevoerd · wijkt af** of **Niet uitgevoerd**.

   | Stap | Handeling | Klopt als |
   | --- | --- | --- |
   | 1–5 | Tik in Woning op Stand 1, Stand 2, Stand 3, Auto en daarna Afwezig. | Alleen de gekozen stand staat aan. De vorige stand ging vanzelf uit (wederzijdse uitsluiting). |
   | 6 | Tik nog een keer op de actieve stand (Afwezig). | Afwezig blijft aan en er gaat geen andere stand aan. Noteer ook een eventuele melding in Woning. |
   | 7 | Kies in het lab, bij HomeKit, een andere stand. | Woning toont binnen enkele seconden alleen die stand, zonder handeling op de iPhone. |
   | 8 | Klik in het lab op **Herstart HomeKit**. | Je ziet hetzelfde accessoire met dezelfde vijf namen, zonder nieuwe koppeling. Auto staat aan (het lab start op Auto), en een stand kiezen werkt weer. Hernoem je vooraf een stand in Woning, dan blijft die naam staan. |

3. **Optionele veiligheidstests** (uitklapblok in dezelfde sectie). Dit zijn geen Orcon-functies, dus overslaan mag. Ze controleren alleen dat algemene opdrachten geen onbedoelde stand kiezen:
   - Siri: alle stopcontacten aan of uit;
   - Siri: alles in de testkamer aan of uit;
   - een scène of automatisering met één stand.

   Verwacht resultaat: bij Siri en de testkamer verandert de stand niet. Bij een scène of automatisering wordt alleen die ene stand actief. Bevestig ook hier wat je werkelijk deed.
4. Kies **Exporteer JSON** en stuur het bestand door. Het bevat geen codes, IP-adressen, controlleridentiteiten of eigen namen.

**Wat als bewijs telt:**

- Alleen een stap met `confirmation` `ok` of `afwijkend` is uitgevoerd én door jou bevestigd (`evidence: true`). Ontvangen HAP-opdrachten zonder bevestiging zijn geen bewijs.
- `labCheck` toont wat het lab zag. Jouw bevestiging is wat Woning toonde. Beide moeten kloppen.
- De eerder aangeleverde export (achtstapswizard) bevat geen bevestigingen. Die geldt niet als bewijs voor Siri-, scène- of automatiseringsgedrag.

Niet getest met een echte iPhone: wat Woning toont bij stap 6 en hoe snel stap 7 zichtbaar wordt.

De RF-blokkade blijft staan totdat daarover een expliciet besluit is genomen.
