# Combined runtime en veiligheid

De vervolgvalidatie staat in [Combined-onderhoud, HomeKit-opslag en beveiliging](PRODUCTION-BLOCKERS.md).

De voorkeur blijft één ESP32-binary met twee onafhankelijke instellingen. De proef gebruikt echt ESP-Matter en de gepinde publieke Espressif HAP-SDK op dezelfde QEMU/OpenETH-interface. De Orcon-adapters delen één gesimuleerde unit. Een geaccepteerde aanvraag krijgt na 400 ms de gesimuleerde unitmelding. De fixture modelleert de bestaande busy-controle. Er is geen fysieke radio of bestaande woning in de proef aangesloten.

## Reproduceren

```sh
ORCON_HAP_SDK=/pad/naar/gepinde-esp-homekit-sdk \
  experiments/apple-home-ux/native/qemu/build-combined.sh
ORCON_HAP_CLIENT=/pad/naar/npm-prefix-met-hap-controller-0.10.2 \
  node experiments/apple-home-ux/native/qemu/test-combined.mjs
```

Docker draait het bestaande gepinde ESP-IDF/QEMU-image. TAP, de test-CA, tijdelijke HAP-codes, Matter-fabric en flashkopieën horen bij één tijdelijke run. Het HAP-testverkeer is op de Mac alleen via loopback beschikbaar. De runner bewaart de seriële metingen onder `idf/build/native-qemu-combined/results/`. De Matter-commissioner gebruikt de test-PAA. Omdat de fixture een synthetische Certification Declaration heeft, gebruikt de testcontroller uitsluitend in deze geïsoleerde proef de bestaande testoptie voor een niet-gecertificeerd accessoire. De TLS-proef verifieert het lokale certificaat en leest een OTA-payload van 2 MiB. Er is geen flashwriter of updatepakket in die proef.

Geef de runner het argument `storage` voor de onafhankelijke opslag- en revocatietests. In de volledige proef start HAP zijn listener vóór CHIP de commissioning opent. De twee pairingvolgordes variëren welke controller vervolgens als eerste koppelt. De precieze opstartvolgorde van de firmware met echte WiFi blijft onderdeel van fysieke validatie.

## Metingen

De HomeKit-firmware linkt op 1.384.576 B en Combined op 1.917.600 B. Combined houdt 1.424.736 B over per slot. Het QEMU-image is kleiner doordat het de volledige webapplicatie, WiFi, unit en radio vervangt door de fixture.

| OpenETH-situatie | Vrij intern | Minimum sinds boot | Grootste blok bij sample | BSD-sockets | Taken |
| --- | ---: | ---: | ---: | ---: | ---: |
| Beide uit | 188.132 B | 185.048 B | 110.592 B | 0 | 10 |
| Alleen Matter, window open | 162.048 B | 158.904 B | 110.592 B | 0 | 12 |
| Alleen HAP, vóór pairing | 154.688 B | 154.204 B | 110.592 B | 3 | 13 |
| HAP geabonneerd vóór Matter-commissioning | 128.452 B | 119.008 B | 110.592 B | 4 | 15 |
| Na Matter-commissioning met HAP-abonnement | 128.460 B | 111.676 B | 110.592 B | 4 | 15 |
| Matter geabonneerd vóór HAP Pair Setup | 129.092 B | 111.708 B | 110.592 B | 3 | 15 |
| Beide subscriptions, twee verschillende HAP-controllers | 127.132 B | 111.708 B | 110.592 B | 6 | 15 |
| Na gelijktijdige HAP- en Matter-writes | 127.552 B | 111.708 B | 110.592 B | 6 | 15 |
| TLS actief, laagste sample tijdens 2 MiB-download | 96.244 B | 91.084 B | 90.112 B | 6¹ | 16¹ |
| Na TLS, vóór 12 HAP-herverbindingen | 127.768 B | 91.084 B | 110.592 B | 5 | 15 |
| Na 12 HAP-herverbindingen | 127.768 B | 91.084 B | 110.592 B | 5 | 15 |
| Na intrekken van de tweede HAP-controller | 127.888 B | 91.084 B | 110.592 B | 5 | 15 |

¹ De socket- en taaktelling tijdens TLS komen uit een eerdere run. De heapmonitor van de eindrun bemonsterde tijdens TLS vaker dan de socket- en taakteller.

Het heapminimum is cumulatief per boot. De seriële logger registreert daarnaast samples en vrije stack per taak. BSD-descriptors tellen niet de raw lwIP-endpoints van CHIP. Met Matter actief liep de vrije Arduino-loopstack terug tot 1.360 B in de eerste belastingproef. HAP alleen hield 5.184 B vrij. De vroegere 596 B is dus specifiek voor de kleinere IDF-hoofdtaak in de HAP-fixture. De gecombineerde Orcon-loop heeft wel een meetbare eigen grens. In de eerste belastingproef bleven minstens 1.820 B vrij op CHIP, 2.564 B op hap-loop, 6.080 B op HTTPD en 5.412 B op de TLS-proeftaak. WiFi, de werkelijk actieve webserver en de flashwriter kunnen die marge veranderen.

Een blijvende Matter-sessie ontving tijdens de proef statusrapporten. Een versleutelde HAP-subscription ontving een statusverandering na de Matter-write. De twee gelijktijdig verstuurde opdrachten konden achtereenvolgens worden verwerkt. Na beide stond precies één gesimuleerde modus aan. De proef omvat één Matter-fabric en twee afzonderlijke HAP-controlleridentiteiten. Na de download konden beide protocollen opnieuw uitlezen. De reconnectreeks geeft zicht op kortetermijnfragmentatie met deze beperkte belasting. Bij de start van HAP Pair Setup was 126.292 B vrije interne heap beschikbaar. Het cumulatieve minimum daarvóór was al lager door de Matter-commissioning.

## Resourcegebruik en stopgedrag

- OpenETH, lwIP, NVS en de IDF-mDNS-responder zijn gedeeld. HAP voegt `_hap._tcp` toe aan die responder. CHIP houdt zijn eigen resolver en DNS-SD-responder. De bestaande Orcon-portwrapper laat beide responders UDP 5353 delen. HAP op de Orcon-responder laten aankondigen vermijdt een derde responder.
- Matter en Orcon gebruiken de IDF-TLS/mbedTLS-bibliotheek. HAP gebruikt daarnaast libsodium, SRP-3072 en per HAP-verbinding de encryptie- en HTTP-sessiestatus. Het delen van sessiebuffers tussen onafhankelijke beveiligde verbindingen of tussen verschillende protocollen zou de lifetimes van die buffers aan elkaar koppelen. De proef wijzigt cryptografie noch certificaatcontrole.
- De lwIP-pool heeft 16 descriptors in de proef. HAP configureert maximaal acht HTTPD-clients en heeft ook een listener en een HTTPD-controlesocket. De SDK gebruikt LRU-verwijdering onder HTTPD-druk. Matter CASE kan meerdere logische sessies via dezelfde UDP-socket bedienen. Het gemeten aantal sockets is daarom een descriptorentelling, ongeacht het aantal fabrics of HAP-koppelingen.
- Het firmwareprofiel gebruikt een Arduino-loopstack van 8.192 B. De vorige zelfstandige HAP-proef riep HAP-start aan in de IDF-hoofdtaak van 3.584 B en hield 596 B vrij. De vergelijking gebruikt de watermarks per taak in de Combined-fixture en houdt rekening met verschillend werk op die taken. Alle diagnostiek in de fixture is begrensd. HAP HTTPD blijft op 12.288 B totdat zijn piek met meerdere gekoppelde controllers en Pair Setup gemeten is.
- Boot met een integratie uit houdt de protocolserver buiten runtime. Onderliggende code en statische data blijven onderdeel van de binary. De uitgeschakelde Matter-bootgate voorkomt ook vroege Matter-telemetrie. Voor HAP blijft de volledige hot de-initialisatie uit de vorige proef onbeschikbaar.

De operationele OTA-grens blijft 76.000 B vrije interne heap en een blok van 32.000 B. Gebruik deze grenzen als ondergrens voor de **gemeten wifi- en TLS-pieken**, inclusief lange reconnectreeksen. Een voorlopige QEMU-screeninggrens van 108.000 B intern en 48.000 B aaneengesloten laat daarboven 32.000 B en 16.000 B ruimte voor wifi-, socket- en allocatorverschillen. Het fysieke margevereiste volgt uit gelijktijdige wifi-, update- en protocolmetingen en blijft open. De QEMU-screeningreserve is geen schatting van het daadwerkelijke wifi-verbruik.

De laagste gemeten TLS-heap liet 15.084 B over boven de harde grens. Daarmee kwam de proef 16.916 B tekort ten opzichte van de voorlopige screeninggrens. Het grootste blok bleef tijdens de bemonsterde TLS-piek boven 32.000 B. Sockets en stack verdienen duurtests voordat er settings worden verlaagd. Eerste meetbare opties zijn de HTTPD-stack en sessielimiet, een OTA-modus die nieuwe pairings tijdelijk blokkeert, en minder probe-telemetrie. Voor elk van die opties moet een herhaalde piekmeting harde winst en behoud van functie laten zien.

De fixture-taak reserveert 8.192 B stack. De bestaande productietaak voor updates reserveert 12.288 B stack en gebruikt een andere HTTP-bufferroute plus zijn verificatie- en flashwriter. Het fixturecertificaat is vertrouwd via de eigen test-CA. De gepinde builds controleren de keten en het serveradres. Datumcontrole is in de bestaande mbedTLS-config uitgeschakeld.

## Outlet-opdrachten in Apple Woning

Het gedocumenteerde HAP-writeverzoek bevat de characteristic, waarde, beveiligde sessie en eventueel de remote-indicatie en aanvullende autorisatiegegevens. De remote-indicatie zegt iets over transport. Een Home Hub kan voor verschillende bronnen dezelfde bevoegde sessie gebruiken. Timed Write identificeert de voorbereide transactie. Geen van deze velden levert ondertekende intentie voor een specifieke tap, Siri-opdracht, scène of automatisering. Een losse geldige `On=true` kan daarom ook van een algemene opdracht komen. Een batch met verschillende keuzes kan worden geweigerd. Vertraging tussen afzonderlijke writes maakt dezelfde keuzes weer individuele aanvragen. [Apple HomeKit ADK, characteristic-writeverzoeken](https://github.com/apple/HomeKitADK/blob/master/HAP/HAP.h)

De virtuele labinterface heeft in de **iPhone-proef** ([RUNTIME-HARDENING.md](RUNTIME-HARDENING.md)) een begrensde trace per ontvangen characteristic-writeverzoek. De trace bewaart tijd, testmarkering, betrokken presets, waarden en een eventueel remote-veld. Paarcodes, verifier, IP-adressen, sessiegegevens, controlleridentiteiten, aanvullende autorisatiedata en aangepaste namen gaan niet in de export.

Gebruik uitsluitend een afzonderlijke Apple-testwoning met het virtuele Outlet-accessoire. Volg de wizard: de vijf standen plus drie controles. Siri, kamer, scène en automatisering zijn alleen optionele veiligheidstests. Start elke stap vlak vóór de handeling en bevestig daarna wat Woning toonde. Alleen bevestigde stappen tellen als bewijs ([DRY-RUN.md §3](DRY-RUN.md#3-resterende-iphone-proef)). Exporteer één JSON. Werkelijke Apple-commando's voor deze reeks vragen een iPhone en zijn in deze fase nog niet waargenomen. De testclient kan afzonderlijke writes en batches leveren. Die zien er aan de accessoirekant hetzelfde uit als een Apple-controller die dezelfde payload stuurt.

**NO-GO voor RF via Outlet.** Mogelijke routes voor productie zijn het bestaande expliciete Siri Shortcut-commando, Matter Fan of een bediening waarbij een afzonderlijke autorisatie de precieze stand opdraagt. Een alleen-lezen HAP-weergave vermijdt het actuatierisico en levert geen Outlet-bediening. De proef houdt de huidige UI-kandidaat voor virtueel onderzoek.

## Opslag en eigendom

De HAP-regio begint bij `0x67C000`, na de bestaande Matter-regio. Bij een onbekend flashformaat, onjuiste namespace, onleesbare pagina of onjuiste binding faalt HAP gesloten. HAP-initialisatie mag alleen de bekende eigen regio openen. De adapter start pas als de firmware een bestaande eigenaar en passende binding kan laden.

De binding is SHA-256 over de bestaande P-256-eigenaarsleutel (publiek gedeelte) en een willekeurige 32-byte inschrijvingsnonce. De nonce zit in `orconown`. De verifier en digest worden samen in één HAP-NVS-blob gecommit. Bèta 2 wist `orconown` bij een fabrieksreset, ook als het `hapkvs` niet kent. Na die reset heeft Combined geen binding. Een nieuwe inschrijving krijgt een nieuwe nonce, ook wanneer dezelfde publieke sleutel wordt teruggezet. Een oudere ongebonden of aan een vorige eigenaar gekoppelde HAP-blob wordt geweigerd. Gewoon uitschakelen, herinschakelen en een terugval zonder reset behouden de binding. Een ongeldig of achtergebleven record wordt niet automatisch overschreven.

Op dezelfde QEMU-flash kon de bekende controller na uitschakelen en herinschakelen opnieuw verifiëren. Een synthetisch gewijzigde eigenaarsbinding weigerde de oude opslag. Een beschadigde HAP-pagina liet de complete standaard-NVS en Matter-NVS byte-identiek. Een gesimuleerde onderbreking in de NVS-index van de setupblob liet HAP eveneens gesloten. De bestaande A/B-hostsimulatie slaagde. De exacte resetlijst van bèta 2 op `2acb083` bevat `orconown`.

Hiermee is er een eigendomsgrens, geen bescherming tegen een aanvaller met schrijfrechten op beide flashregio's. Een gecontroleerde wisactie voor de geverifieerde HAP-regio en een beheerroute voor eigendomsoverdracht ontbreken nog. Bèta 2 laat de oude HAP-bytes fysiek achter. Tests met een integrale A/B-firmwarewissel naar bèta 2 en terug, definitieve factory wipe en echte stroomonderbreking tijdens een NVS-commit blijven vereist voor productiegoedkeuring.

## Provisioning en beheer

De probe-route voor setup is owner-only en valideert sessie, Host/Origin, JSON-contenttype en CSRF-token via de bestaande beheerfunctie. De route accepteert uitsluitend eerste provisioning in een lege setuprecord. De opslag en diagnostiek retourneren geen SRP-materiaal. De SRP-verifier is gevoelig omdat het koppelgeheim acht cijfers heeft. HTTP op een gedeeld LAN beschermt de verifier, sessiecookie en eigenaarshandelingen niet tegen een aanwezige netwerkpartij. Deze route blijft een dry-run hulpmiddel. Een toekomstige versie vereist een vertrouwelijk, expliciet beveiligd kanaal voor de eerste provisioning.

De gepinde HAP-SDK weigert nieuw Pair Setup zodra een controller is gekoppeld. Gekoppelde admins beheren individuele controllers via versleutelde HAP Pairings. De SDK accepteert geen losse Pairing-mutatie als vertrouwensbewijs van een ongekoppelde controller. De ingebouwde tienminutentimer stopt een aankondiging. In de gepinde bron blokkeert die timer een directe Pair Setup-aanvraag op de bestaande HTTP-listener niet. De afzonderlijke SRP-transactietimer is 40 seconden. Voor productie is daarom een expliciet begrensd, ook op de listener afdwingbaar koppelvenster nodig. [Gepinde publieke Espressif SDK, Pair Setup](https://github.com/espressif/esp-homekit-sdk/blob/3b1229f99476cb720f4117a9fd733bb29b0560ab/components/homekit/esp_hap_core/src/esp_hap_pair_setup.c)

QEMU weigerde onversleutelde toegang tot de accessoire-inventaris. Een gekoppelde admin kon een tweede, niet-administratieve controller toevoegen en weer intrekken. Daarna weigerde Pair Verify de ingetrokken controller met HAP-authenticatiefout 2. De administrator bleef gekoppeld.

De probe-only beheerpagina `/native-probe` slaat Matter en Apple HomeKit afzonderlijk op. De instellingen gelden na herstart. De pagina waarschuwt voor dubbele accessoires in dezelfde Woning en onderscheidt uitschakelen van definitief verwijderen. Er is geen productiewizard of verwijderknop.

## Besluiten

| Onderdeel | GO / NO-GO | Reikwijdte |
| --- | --- | --- |
| Combined, beide integraties actief | **GO** lokaal · **NO-GO** voor uitrol | Overlappende protocollen en bediening werken via QEMU/OpenETH. Fysieke WiFi- en OTA-pieken staan open. |
| Combined, alleen Matter | **GO** lokaal | Matter start met HAP buiten runtime. Een fysieke herstart met bestaande fabrics is nog niet uitgevoerd. |
| Combined, alleen HomeKit | **GO** voor de dry-run | HAP werkt met Matter buiten runtime. Productieprovisioning en Outlet-actuatie blijven geblokkeerd. |
| OTA-geheugenbudget | **NO-GO** voor een kandidaat | QEMU passeert de harde grens en haalt de voorlopige heapreserve niet. TLS-read mist de echte flashwriter, WiFi en het volledige updatepad. |
| Opslag en rollback | **NO-GO** voor productie | Schade-isolatie slaagt in de fixture. De hele bèta 2/Combined A/B-keten en duurzaam wissen vragen validatie. |
| Eigendomsoverdracht | **NO-GO** voor productie | Een gewijzigde binding blokkeert oude koppelingen. Definitief gecontroleerd wissen en opnieuw provisionen ontbreken. |
| HomeKit Outlet-bediening | **NO-GO** voor RF | Een geautoriseerde losse write toont geen intentie. De virtuele Woning-proef kan precies vastleggen welke verzoeken Apple genereert. |

Alleen de fysieke Heltec kan werkelijk aantonen wat WiFi, opnieuw aanmelden bij de router, ESP32-radio/interruptbelasting, flashschrijven, spanningsverlies en het bootloaderpad samen doen met de stabiele interne heap, het grootste vrije blok, taakstacks en netwerkverbindingen. Apple Woning/Siri vereist daarnaast een echte Apple-controller. De huidige fase bouwt of ondertekent geen OTA-kandidaat.
