# Native Orcon-integratieproef op ESP32

De vervolgproef en haar meetresultaten staan in [Combined runtime en veiligheid](COMBINED.md).

Vier lokale, ongetekende ESP-IDF 5.5.5-builds vergelijken Control, Matter, HomeKit en Combined. Alle vier hebben dezelfde Orcon-bronnen, dezelfde partitie-indeling en de droge RF-backend. De experimentele build sluit hardware-TX, RF-pairing en het productieprofiel via compileercontroles uit. Control is daardoor een **vergelijkingsbasis in dry-run**. De productiebinary van bèta 2 is een afzonderlijke referentie. Timer maakt geen deel uit van de HAP-adapter.

De HomeKit-adapter koppelt één zelfstandig HAP-accessoire met vijf Outlet-services aan de centrale Orcon-toelatingscontrole. Een HomeKit-write wordt in een 500-ms-venster verzameld. Verschillende keuzes worden verworpen en een herhaling van de waargenomen unitstand levert geen nieuwe aanvraag op. De Orcon-loop voert de toelatingscontrole uit. Zowel `On` als `OutletInUse` volgen de door Orcon gelezen unitstand. Bij gebrek aan een unitmelding toont de adapter alle standen uit. De QEMU-proef gebruikt expliciet een nepunit om status-terugmelding te meten. Het geïntegreerde image gebruikt de bestaande centrale unitstatus.

## Lokale builds en tests

Gebruik de publieke Espressif SDK op exact `3b1229f99476cb720f4117a9fd733bb29b0560ab` met haar submodules. De bouwscripts controleren die checkout op commit en schone status en passen daarna [hap-sdk.patch](hap-sdk.patch) toe op een kopie in de container (sessieveilig sluiten, koppelingsbeheer; zie [RUNTIME-HARDENING-2.md](RUNTIME-HARDENING-2.md)). De bouwscripts gebruiken de gepinde ESP-Matter-container van het project. De bestaande productiebuild houdt zijn standaard CMake-instellingen. De probe heeft een eigen buildmap en dependency-lock per profiel. Het bouwscript maakt uitsluitend lokale images voor meting. De releaseworkflow, ondertekening en installatie vallen buiten deze proef.

```sh
ORCON_HAP_SDK=/pad/naar/esp-homekit-sdk experiments/apple-home-ux/native/build.sh
c++ -std=c++17 -Wall -Wextra -Werror experiments/apple-home-ux/native/test_selection.cpp -o /tmp/orcon-native-selection
/tmp/orcon-native-selection
bash test/run_host_tests.sh
python3 -B tools/test_tx_poc_safety.py
python3 -B tools/test_ab_transition.py
```

De vier resultaten staan onder `idf/build/native-{control,matter,homekit,combined}/`. De geïsoleerde HAP-proef bouwt dezelfde adapter op geëmuleerd OpenETH met een tijdelijke SRP-verifier. De hostclient gebruikt `hap-controller` 0.10.2 uit een afzonderlijk npm-prefix. De QEMU-container is die uit de bestaande Matter-test. De TCP-forward luistert op host-loopback.

```sh
ORCON_HAP_SDK=/pad/naar/esp-homekit-sdk experiments/apple-home-ux/native/qemu/build.sh
ORCON_HAP_CLIENT=/pad/naar/testclient-prefix node experiments/apple-home-ux/native/qemu/test.mjs
experiments/apple-home-ux/native/qemu/boot-profiles.sh
```

## Vier vergelijkbare firmwarebuilds

De vier ESP32-images zijn lokaal gelinkt. De partitietabel is byte-identiek in alle builds en elk OTA-slot is 3.342.336 bytes. De marge hieronder geldt voor de lokaal gemeten app-binary. De bestaande update- en handtekeningcontrole is meegebouwd. De grootte van een ondertekende bundel en het gedrag tijdens een volledige OTA zijn nog te valideren.

| Profiel | App-binary | Vrij in één OTA-slot | Statisch DRAM | Statisch IRAM | Besluit voor deze fase |
| --- | ---: | ---: | ---: | ---: | --- |
| Control | 1.215.056 B | 2.127.280 B | 71.152 B | 54.107 B | **GO** als lokale dry-run-vergelijkingsbasis. |
| Matter | 1.750.576 B | 1.591.760 B | 118.568 B | 54.307 B | **CONDITIONAL GO** voor de bestaande Matter-route. De protocolfixture slaagt. Wifi en OTA van dit profiel vragen latere validatie. |
| HomeKit | 1.381.600 B | 1.960.736 B | 75.104 B | 54.223 B | **CONDITIONAL GO** voor verdere HAP-validatie zonder RF. **NO-GO** voor RF-productiebediening via Outlet. |
| Combined | 1.914.640 B | 1.427.696 B | 122.200 B | 54.331 B | **BLOCKED** voor actieve dubbele integratie en OTA. De binaire grootte past. Gelijktijdige sessies, geheugenpieken en rollback met HAP-state moeten nog worden aangetoond. |

HomeKit voegt 166.544 B flash en 3.952 B statisch DRAM toe aan Control. Bovenop Matter voegt HAP 164.064 B flash en 3.632 B statisch DRAM toe. Het IDF-linkmodel gebruikt één archief per gedeelde IDF-component. Deze verschillen zijn gemeten linkresultaten en zeggen hoeveel elk profiel toevoegt. Heap, fragmentatie en taakstacks worden apart gemeten.

De hostregressies, RF-veiligheidstest en A/B-simulatie slaagden. De directe-aanroepcontrole op alle vier finale ELF-bestanden vond `radio::sendFrame` nergens en uitsluitend de `DryRunBackend`-vtable voor het experimentele zendpad. De checker analyseert directe aanroepen. De compileercontroles begrenzen de RF-configuratie aanvullend.

## Schakelen en opslag

De owner-route `GET /api/native-probe` geeft capability-, status-, heap- en taakgegevens terug. `POST /api/native-probe` accepteert exact twee booleans `matter` en `hap`. Het opgeslagen bitmasker krijgt pas bij herstart effect. Een uitgeschakelde integratie initialiseert haar netwerkserver, modellen en pairingopslag dan niet. HAP staat standaard uit. In een gecombineerde binary blijven de compileertijd toegewezen bytes van beide stacks onderdeel van het image.

De owner-route `POST /api/native-probe/hap-setup` verwacht een setup-ID van vier tekens en publiek SDK-compatibele hexvelden `salt` en `verifier` van respectievelijk 16 en 384 bytes. De route kan uitsluitend de eerste provisioning in de afgescheiden HAP-opslag vastleggen. HomeKit gebruikt de gewone, beveiligde HAP-koppeling na wifi-configuratie. Het HAP-webprotocol gebruikt eigen TCP-poort 51826 en deelt het bestaande IDF-mDNS met Orcon. Een SDK-startfout sluit de HAP-listener. De setupwaarde en controllergegevens staan buiten de diagnostiek. De huidige HTTP-beheerroute vereist voor een latere kandidaat nog een beoordeling van de overdracht van de verifier en het koppelvenster op een gedeeld LAN.

| Gebied | Gebruik |
| --- | --- |
| Bestaande NVS | Orcon behoudt de bestaande eigenaarssleutels, wifi, RF-profielen en identiteit. Alleen de probe leest of schrijft de enable-instelling `orconProbe`. |
| SPIFFS `0x670000–0x67BFFF` | Bestaande Matter-regio `chipkvs`. De enable-instelling of HAP-provisioning wist deze niet. |
| SPIFFS `0x67C000–0x687FFF` | Probe-regio `hapkvs` voor HAP-identiteit, pairing, verifier en aangepaste namen. De proef weigert vreemde bytes en vreemde namespaces. De SDK mag de regio niet automatisch wissen. |
| Laatste twee sectoren van SPIFFS | Bestaande eigenaarssentinel. Beide protocolregio’s eindigen ervoor. |
| OTA-partities | Bestaande `ota_0` en `ota_1` blijven 0x330000 bytes per slot. De A/B-simulatie meet de bestaande rollbacklogica. Een volledige upgrade/rollback die nieuwe HAP-state meeneemt is een afzonderlijke vervolgproef. |

De fabrieksreset van eerdere firmware kent de nieuwe HAP-regio niet. Een productievoorstel moet verifiëren hoe HAP-koppelingen bij eigendomsoverdracht gecontroleerd worden gewist, ook na rollback. Gewoon uitschakelen of herstarten laat ze staan.

## Stoppen en gedeelde componenten

De gepinde SDK biedt geen volledige HAP-de-initialisatie. `hap_stop()` stopt HAP-advertentie, taken, eventqueue en HTTP-server, maar laat database, pairinginformatie in RAM en geïnitialiseerde opslag achter. De proef gebruikt een herstart voor een volledige off-toestand. Matter kent in deze Orcon-integratie eveneens boot-time enable. Start van de Matter-telemetrie en de CHIP-stack wordt bij uitgeschakeld Matter overgeslagen. Het bestaande tijdelijke updatebootpad blijft beschikbaar.

Control, Matter en HAP gebruiken dezelfde IDF Wi-Fi-, lwIP-, NVS-, mDNS- en mbedTLS-componenten. CHIP heeft daarnaast zijn eigen discovery-responder boven dezelfde UDP-poort. HAP gebruikt de bestaande IDF-responder en voegt alleen zijn eigen DNS-SD-service toe. De public SDK gebruikt daarnaast libsodium, SRP en HAP HTTP-sessiebuffers. Er is geen technische basis gevonden om die libraries te vervangen zonder afzonderlijke compatibiliteits- en beveiligingstoets. De gecombineerde configuratie moet met actieve HAP- en Matter-sessies nog aantonen dat de gedeelde socketpool, vrij heap, grootste blok en OTA-TLS-piek passen.

## Gemeten in QEMU

De vier ongewijzigde app-images zijn in QEMU gemeten vóór de netwerkstart. QEMU stopt vervolgens bij de ESP32-wifi-PHY, die het niet emuleert. De HAP-fixture met OpenETH en de afzonderlijke Matter-fixture hieronder meten daarom de protocollen onafhankelijk van deze koude start.

| Profiel na vroege initialisatie | Vrije interne heap | Minimum sinds boot | Grootste blok | Taken | Vrije stack op het laagste punt van de Arduino-loop |
| --- | ---: | ---: | ---: | ---: | ---: |
| Control | 232.984 B | 230.572 B | 110.592 B | 6 | 6.068 B |
| Matter | 178.604 B | 178.604 B | 110.592 B | 8 | 5.924 B |
| HomeKit, HAP standaard uit | 226.624 B | 224.136 B | 110.592 B | 7 | 5.948 B |
| Combined, Matter aan en HAP uit | 174.972 B | 174.972 B | 110.592 B | 8 | 5.876 B |
| Combined, beide uit via opgeslagen instelling | 179.364 B | 176.904 B | 110.592 B | 7 | 5.936 B |

In de laatstgenoemde run had Combined één taak minder en 4.392 B meer vrije interne heap dan Combined met Matter aan. Dit meet alleen de uitgespaarde vroege initialisatie. De volledige Matter-stack start later en haar geheugengebruik valt buiten deze vergelijking.

De aparte HAP/OpenETH-fixture voltooide Pair Setup in 1.251 ms op de QEMU-host en gebruikte daarna de bestaande sleutels voor Pair Verify. Een geabonneerde, versleutelde verbinding zag de vorige ventilatiestand uitgaan. Eén selectie werd toegepast. Een herhaling en een gecombineerde aan-opdracht op alle vijf outlets voegden geen selectie toe. Na herstart op dezelfde emulatieflash bleven de pairing, vijf service-IID’s en aangepaste `ConfiguredName` behouden.

| HAP-fixture | Vrije interne heap | Minimum interne heap sinds boot | Grootste blok | Taken | Hoofdtaak minimum vrije stack |
| --- | ---: | ---: | ---: | ---: | ---: |
| Netwerk actief, vóór HAP | 244.204 B | 244.204 B | 122.880 B | 11 | 1.716 B |
| HAP gereed | 215.864 B | 215.496 B | 110.592 B | 13 | 596 B |
| Gekoppeld, één actieve verbinding en subscription, na writes | 215.188 B | 207.288 B | 110.592 B | 13 | 596 B |
| HAP gestopt, na sluiten van de client | 238.156 B | 207.288 B | 110.592 B | 11 | 596 B |

Bij `PAIRING_STARTED` was 212.992 B intern vrij. Het laagste punt van 207.288 B omvat de hele proef. Er is geen geïsoleerde heapmeting voor uitsluitend elke cryptofase. De laagste vrije stack was 2.704 B in de HAP-loop en 5.404 B in de HTTP-taak met 12.288 B toegewezen stack. Na stoppen kwam 22.968 B vrij ten opzichte van de gekoppelde meting. Er bleef 6.048 B meer in gebruik dan vóór HAP en het grootste blok herstelde niet. Met herstart begon de nieuwe QEMU-run vóór HAP opnieuw op 244.204 B. Deze waarden horen bij de Ethernet-fixture en zijn geen meting van wifi of Combined.

De bestaande Matter-QEMU-fixture zonder bridge slaagde opnieuw met 46/46 controles. Bij Matter-ready waren 176.252 B interne heap vrij en 175.736 B als minimum gemeten. Dit is een aparte Matter-fixture. De bestaande commissioningproef van de projectbasis legde eerder operationele CASE-uitlezing en -bediening vast. Gelijktijdige HAP Pair Setup, Matter commissioning en OTA-TLS zijn open.

Op de echte Heltec blijven wifi-geheugen, herverbinding, actieve sessies en subscriptions van beide protocollen, de crypto- en OTA-TLS-piek en de interne heapfragmentatie open. De bestaande OTA-code vereist minstens 76.000 B vrije interne heap en een vrij blok van 32.000 B. Voor kandidaatvoorbereiding moeten die grenzen met lopende sessies worden onderbouwd en moet het ontwerp voor opslag, terugval en eigenaarsoverdracht worden gevalideerd. Een ondertekende A/B-upgrade en terugval blijven afzonderlijke acceptatieproeven voor een eventueel later geautoriseerde kandidaat.

## Productierisico van Outlet

Een HAP `On=true` uit een Siri-categorieopdracht, scène of automatisering draagt geen betrouwbare aanwijzing dat de gebruiker bewust één preset koos. Een batch met meerdere verschillende writes wordt verworpen. Eén losse write of writes ruim na elkaar kunnen alsnog als aparte aanvragen doorkomen. Deze ambiguïteit is een **NO-GO voor RF-productiebediening** via de gekozen Outlet-interface zolang die brede opdrachten niet betrouwbaar begrensd kunnen worden. De iPhone-proef meet welke opdrachten Apple werkelijk verstuurt. De no-RF firmware laat dit risico veilig onderzoeken.

[UX, hardwaregrenzen en oorspronkelijke haalbaarheid](../NATIVE-HOMEKIT.md)
