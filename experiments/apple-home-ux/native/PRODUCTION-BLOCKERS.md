# Combined-onderhoud, HomeKit-opslag en beveiliging

De vervolgfasen staan in [RUNTIME-HARDENING.md](RUNTIME-HARDENING.md) (webtimeout, geheugen, duurtest) en [RUNTIME-HARDENING-2.md](RUNTIME-HARDENING-2.md) (HAP-sessiefix, M3, HTTPS-beheerboot, certificaatvertrouwen, TIME_WAIT). De GO/NO-GO-matrix in hoofdstuk 10 van de laatste vervangt de tabel onderaan.

Deze fase werkt verder vanaf cf91f42. Combined blijft één firmware met afzonderlijk instelbare integraties. De tests blijven op host en virtuele ESP32-flash. HAP-bediening in het firmwareprofiel is compile-time beperkt tot de bestaande RF-vrije dry-run.

## Onderhoudsboot en terugkeer

De owner-route voor updateherstart gebruikt de bestaande RTC-aanvraag. Die is alleen geldig na een softwareherstart en wordt bij het lezen gewist. De boot overslaat de Matter-init inclusief vroege diagnostiektaken en de volledige HAP-init. Integratie-instellingen en koppelingen blijven behouden. WiFi, webauthenticatie en de gewone ondertekende A/B-updateketen blijven beschikbaar. Installeren terwijl een integratie is ingesteld vereist eerst de onderhoudsboot. De gebruikelijke firmwarevarianten houden hun bestaande beleid.

Annuleren laat de download veilig uitlopen tot het eerstvolgende afbreekpunt. Het breekt flashbewerkingen niet hard af en trekt een al geselecteerd, gevalideerd image niet terug. De gewone boot keert terug na annulering, na een mislukte controle of installatie, of na tien minuten zonder lopende update. Een al gestarte job heeft zijn eigen bestaande eindtijd. Een spontane reboot, watchdog of stroomonderbreking consumeert geen nieuwe onderhoudsboot. De volgende nieuwe firmware bevestigt pas bij een geldige eigenaarssleutel, een gezonde wifi- en ontvangerstart en de vereiste integratiegereedheid. Een ingestelde, nog ongeprovisioneerde HAP-server blokkeert definitieve bevestiging.

De Combined-writer houdt de eerste 4 KiB van de app buiten flash totdat grootte, SHA-256 en het bestaande manifest- en imagebeleid slagen. Pas dan schrijft hij de header, laat ESP-IDF het volledige app-image valideren en verandert hij het opstartslot. Daardoor kan het tweede slot tijdens de overdracht niet op een complete app lijken. De experimentele writer vereist een onversleutelde doelpartitie. De bestaande firmwarevarianten houden hun oorspronkelijke flashwriter.

De hostproeven voeren de bestaande download-, manifest- en updatebeleidslogica uit. Ze dekken DNS-falen, verbindingsverlies, een ongeldige handtekening, beschadigde firmware, onvoldoende heap, afgebroken writes, interlocks en A/B-rollbacks. De QEMU-test gebruikt TLS en de echte ESP-IDF-flashwriter met dezelfde uitgestelde header. Bevestiging van de volledige route tegen de echte releasesleutel en een succesvolle OTA over fysieke wifi blijven afzonderlijke bewijzen. Voor deze fase is geen bundel getekend.

Bij een abrupte QEMU-stop na de laatste downloadbyte bevatte app1 de complete imagebody. De eerste 4 KiB waren leeg en de OTA-selectiedata byte-identiek. De koude herstart koos opnieuw app0. In afzonderlijke runs weigerde de fixture een afgebroken overdracht en een verkeerde SHA-256, en valideerde hij het ongewijzigde image via ESP-IDF.

## Provisioning en koppelvenster

1. De owner-route neemt een lege JSON-aanvraag aan. De ESP32 maakt zelf een setup-ID, salt en SRP-3072-verifier. De verifier wordt afgeleid met de SRP-groep van de gepinde Espressif SDK. De code gaat niet naar HTTP, diagnostiek of NVS.
2. Bij een ongekoppelde boot krijgt HAP een nieuwe, lokale code en verifier in RAM. De accessoire-identiteit en service-ID’s blijven stabiel. Een gekoppelde boot kan Pair Verify uitvoeren zonder code. Na intrekking van de laatste beheerder op zo’n boot is een herstart nodig voor een nieuwe code.
3. De eigenaar vraagt het venster aan. Na de websessie-, Origin- en CSRF-controle verschijnt een verzoek op het OLED. De bestaande PRG-knop bevestigt binnen 45 seconden. Het OLED toont alleen dan de code. Bij overschrijding of bij wegvallend netwerk verdwijnt zij.
4. De Pair Setup-handler is standaard gesloten en controleert tijd en pogingenteller. Het venster duurt twee minuten. Hoogstens vijf starts kunnen per boot de SDK bereiken. Een latere fase hoort bij het socket van de huidige poging. Het venster sluit via owner-route, PRG, tijdsverloop, succesvol koppelen of netwerkverlies. De afwijzing werkt ook op het rechtstreeks bekende IP-adres en de HAP-poort.
5. Sluiten serialiseert met de lopende SDK-request. Een al toegelaten HTTP-fase mag kort afronden. De resterende Pair Setup-transactie wordt gesloten. Na de bevestiging van sluiten kan de oude transactie niet verder. Pair Verify, bestaande versleutelde verbindingen en HAP Pairings voor gekoppelde admins behouden hun SDK-pad.

OLED en knop vormen hier het vertrouwelijke kanaal en de lokale bevestiging. Wifi blijft het enige datatransport. Het bestaande owner-webbeheer gebruikt nog HTTP. SameSite, HttpOnly, Origin en het CSRF-token beschermen tegen cross-site misbruik en leveren geen LAN-vertrouwelijkheid. Eerste inrichting en wissen blijven dry-run beheerhandelingen. Voor productievrijgave is een vertrouwd HTTPS-kanaal nodig voor administratieve mutaties. Een passende eerste truststap is een per apparaat gegenereerd lokaal TLS-certificaat waarvan de eigenaar de vingerafdruk via het OLED controleert. Gebruik daarna alleen HTTPS voor de beheersessie en reset/provisioning. Browsercompatibiliteit en sleutel-/certificaatrotatie horen in die acceptatie. Een bestaande, versleutelde HAP-beheerderssessie kan via het standaard Pairings-protocol extra controllers toevoegen. Die functie staat los van eerste Pair Setup. [Espressif HomeKit SDK en setupverifier](https://github.com/espressif/esp-homekit-sdk/blob/3b1229f99476cb720f4117a9fd733bb29b0560ab/README.md)

### OTA en TLS-datumcontrole

De gepinde mbedTLS-configuratie heeft CONFIG_MBEDTLS_HAVE_TIME_DATE uit. De bestaande OTA-client zet bij een koude start geen betrouwbare tijd vóór de handshake. Met de instelling uit blijft controle van keten, vastgezette vertrouwde roots en hostnaam actief. De geldigheidsperiode van een certificaat wordt niet afgedwongen. Dat vergroot de bruikbare periode van een verlopen of nog niet geldig certificaat als de sleutel in verkeerde handen komt. De ondertekende Orcon-manifesten, imagehashes en versierangorde blijven afzonderlijke barrières. [Espressif ESP-IDF TLS-datumcontrole](https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32/api-reference/kconfig-reference.html#config-mbedtls-have-time-date)

Een compatibele productiestap is eerst tijd met geauthenticeerde herkomst en een behouden ondergrens beschikbaar maken, daarna datumcontrole aanzetten. Gebruik bijvoorbeeld een apart gepind tijdanker of door de eigenaar geauthenticeerde initiële tijd, plus een monotone ondergrens over herstarts. Onbeveiligde SNTP kan de klok bijregelen nadat het anker geldig is. Als tijd ontbreekt, moet online OTA gecontroleerd weigeren. Een offline, ondertekende upload over het vertrouwde lokale beheerkanaal blijft beschikbaar. Er is geen wijziging aan bestaande OTA-trustroots of de datumconfiguratie in deze fase.

## Eigendom en wissen

De binding van setup en bestaande accountgegevens blijft SHA-256 over de publieke eigenaarssleutel en de inschrijvingsnonce in de namespace orconown. De resetlijst van bèta 2 bevat die namespace. Fabrieksreset daar invalideert dus logisch de oude binding, terwijl de oudere firmware de HAP-regio fysiek laat staan.

De owner-only HAP-reset heeft een afzonderlijke bevestiging. Hij classificeert eerst alle HAP-pagina’s en accepteert uitsluitend bekende HAP-opslag op het vastgelegde adres. Daarna slaat hij een duurzame intentie met de huidige eigenaarsbinding op. Op de volgende gewone boot controleert hij die binding opnieuw. Hij wist exact 0x67C000–0x687FFF voordat de HAP-database mag worden geopend. De intentie wordt pas verwijderd na een geslaagde erase. Een stroomonderbreking tijdens de erase houdt de intentie vast en zorgt bij dezelfde eigenaar voor een nieuwe erase van precies hetzelfde bereik. Vreemde opslag zonder eerder geautoriseerde intentie wordt geweigerd. Matter-, WiFi-, RF-, account- en partitiegegevens vallen buiten het bereik. Uitschakelen gebruikt geen wisroute.

In QEMU zijn Pair Verify na uit/aan, geweigerde toegang met een gewijzigde binding, beschadigde en onderbroken HAP-opslag, selectieve HAP-erase en daarna een nieuwe pairing reproduceerbaar. De vergelijking na de erase controleert de complete standaard-NVS en Matter-NVS byte voor byte. Individuele intrekking via HAP Pairings werd bevestigd met afwijzing van de ingetrokken controller en blijvende toegang voor de beheerder. De firmware gebruikt de bestaande reset en ownerregistratie van bèta 2. Een volledige eigendomsoverdracht met de echte wifi-installatiewizard vraagt fysieke acceptatie.

## Korte iPhone-proef

De wizard **iPhone-proef · Orcon-afstandsbediening in Woning** volgt de afstandsbediening:

- de vijf standen, met wederzijdse uitsluiting;
- de actieve stand opnieuw kiezen;
- een stand vanuit het lab;
- naam en koppeling na een herstart.

Siri, kamerbediening, scènes en automatiseringen zijn optionele veiligheidstests en geen Orcon-functie. Alleen stappen die de eigenaar bevestigt, tellen. Werkwijze: [DRY-RUN.md §3](DRY-RUN.md#3-resterende-iphone-proef). Een geautoriseerde enkele HAP On-write blijft als protocolbericht ambigu. Het RF-pad blijft daarom geblokkeerd.

## Reproduceren en acceptatie

De scripts bouwen alleen lokale testimages. Gebruik de gepinde publieke SDK en een lokale IP-testclient hap-controller 0.10.2. Alle TAP-netwerken, controllersleutels en TLS-certificaten in de fixture zijn tijdelijk. Logbestanden staan onder idf/build/native-qemu-combined/results. De maintenance- en trial-scenario’s schrijven uitsluitend in een virtuele flashkopie.

```sh
ORCON_HAP_SDK=/pad/naar/gepinde-esp-homekit-sdk \
  experiments/apple-home-ux/native/qemu/build-combined.sh
ORCON_HAP_CLIENT=/pad/naar/testclient-prefix \
  node experiments/apple-home-ux/native/qemu/test-combined.mjs storage
ORCON_BETA2_IMAGE=/pad/naar/lokaal-beta2-image.bin \
  node experiments/apple-home-ux/native/qemu/test-combined.mjs maintenance
ORCON_HAP_CLIENT=/pad/naar/testclient-prefix ORCON_TRIAL_IMAGE=/pad/naar/lokaal-appimage.bin \
  node experiments/apple-home-ux/native/qemu/test-combined.mjs trial
ORCON_HAP_CLIENT=/pad/naar/testclient-prefix ORCON_SOAK_MS=180000 \
  node experiments/apple-home-ux/native/qemu/test-combined.mjs soak
```

Herhaal trial met de lokale bèta 2 en de Combined-app. De runner vergelijkt app1 byte voor byte met het invoerbestand. Hij gebruikt het echte partitieschema, de echte ESP-IDF-bootselector en de echte rollback van een onbevestigde proefboot. De wifi-PHY kan in QEMU niet worden voltooid. Na de terugval start de runner een verse emulator op dezelfde flash zodat een eventueel achtergebleven QEMU-timer bij de softwareherstart geen geslaagde koude terugval voorwendt. De route draagt geen echte productiesleutels of -koppelingen naar de fixture.

Beide images doorliepen app1 → proefboot → terugval naar app0. De bekende HAP-controller verifieerde opnieuw en de Matter-controller kreeg opnieuw een CASE-abonnement op de teruggezette flash. De precieze testbestanden zijn hieronder opgenomen. App0 is de virtuele fixture. Een echte installatie van Combined boven op bevestigde bèta 2 en de daaropvolgende succesvolle wifi-bevestiging zijn hiermee nog niet bewezen.

| Lokaal proefimage | Bytes | SHA-256 |
| --- | ---: | --- |
| Bèta 2-validatiebestand | 1.758.736 | 26d82fa7256118691140d4cda655672b97de909feee267cbfd61c56c6ab7d701 |
| Combined-dry-run | 1.925.280 | feadc78461bf768b035445284edbaec3dc1adbbc029190d38d9695485ada6837 |

De OTA-grenzen van 76.000 B interne heap en 32.000 B grootste blok zitten in de firmware vóór een job en opnieuw vóór een TLS-handshake. De voorlopige grenzen van 108.000 B en 48.000 B zijn screeningcriteria voor de hele normaalgebruikproef. Onderhoud scheidt de zwaarste OTA-piek van de normale dual-protocolbelasting. Beide situaties krijgen een afzonderlijk oordeel.

Voor de fysieke acceptatie blijven één wifi-duurproef onder dual-protocolbelasting en één A/B-ronde met behoud van instellingen en koppelingen nodig. Meet heap, minimum, grootste blok, loop- en protostaakstacks tijdens gewone bediening en wifi-herverbinding. Neem in dezelfde OTA-acceptatie de annulering, fysieke onderbreking en de terugkeer naar de normale boot mee. De echte OLED/PRG-handeling en de oude bèta 2-reset met nieuwe eigenaar horen bij die hardwareacceptatie. De virtuele tests kunnen al vóór die acceptatie herhaald worden.

## Gemeten geheugen en beslissingen

De lokale Combined-dry-run is 1.925.280 B. Er blijft 1.417.056 B beschikbaar in een app-slot van 3.342.336 B. De partitie-indeling is onveranderd.

| QEMU-situatie | Minimum interne heap sinds boot | Grootste blok bij sample |
| --- | ---: | ---: |
| Eerdere 2 MiB TLS-proef met beide integraties actief | 91.084 B | 90.112 B tijdens de TLS-piek |
| 2 MiB TLS in onderhoud zonder beide integraties | 154.788 B | 110.592 B na TLS |
| Onderhoud na transportbreuk, verkeerde hash en volledige ESP-IDF-write | 150.360 B | 110.592 B na flash |
| Eerste duurproef met twee HAP-controllers, Matter, en lokale webrequests | 106.872 B | 110.592 B bij de gerapporteerde snapshots |
| Herhaalde duurproef met afzonderlijke webverbindingen | 102.308 B | 102.400 B als laagste monitorsample |

Dezelfde 2 MiB TLS-proef had in onderhoud 63.704 B meer interne heap over dan de eerdere run met beide integraties actief. De flashreeks gebruikt daarnaast de eerste-sectorbuffer en ESP-IDF. Het minimum ligt nog 74.360 B boven de harde interne OTA-grens. De test heeft geen fysieke wifi-, flashslijtage- of voedingsvariabelen.

In de eerste duurproef volgde na 65 complete cycli een webtimeout. Met afzonderlijke HTTP-verbindingen voltooide de tweede run 130 cycli en 194 bevestigde gesimuleerde standwissels in 181 seconden. Die run miste de normale heapscreening met 5.692 B. De vrije stackwatermarks waren ten minste 1.368 B voor de Arduino-loop, 1.956 B voor CHIP, 1.932 B voor de HAP-loop en 6.056 B voor HAP-HTTPD. In de onderhoudsproef bleven minstens 5.400 B vrije loopstack en 5.188 B op de TLS-proeftaak over. De webfixture gebruikt Arduino WebServer met een kleine synthetische route. De echte owner-authenticatie, fysieke wifi en netwerkonderbrekingen horen bij een langere fysieke duurproef voordat een kandidaat kan worden overwogen.

De hosttests, de virtuele regressies, de A/B-hostsimulatie en de statische RF-veiligheidstests slaagden. De laatste Combined-ELF heeft uitsluitend de DryRunBackend voor het experimentele zendpad. De controle van directe aanroepen vond geen gekoppelde radio::sendFrame.

| Onderdeel | Status | Bewijs en resterende acceptatie |
| --- | --- | --- |
| Onderhoudsboot | **GO virtueel** | Eenmalige bootgate, overgang na fout of annulering en veel grotere TLS-marge. Bevestig het echte owner-pad met wifi bij de eerstvolgende geautoriseerde fysieke test. |
| OTA-writer en rollback | **GO virtueel**, **NO-GO kandidaat** | De echte writer, beide app-slots en bootloader zijn bruikbaar in de fixture. Ondertekende end-to-end-installatie, fysieke onderbreking en gezonde proefboot met wifi blijven open. |
| Normaal gebruik Combined | **NO-GO** voor uitrol | Beide duurproeven kwamen onder de interne heapgrens. Houd de grens aan bij een nieuwe meting. |
| HomeKit-only reset en intrekken | **GO virtueel** | Oude controller geweigerd, overig NVS behouden en koppelen na HAP-erase geslaagd. Echte reset via owner-UI en PRG-validatie volgen fysiek. |
| Eigendomsoverdracht | **NO-GO productie** | Logische isolatie en afzonderlijke erase zijn aantoonbaar. De complete nieuwe-ownerketen via bèta 2 en de vertrouwelijke beheerroute zijn open. |
| HAP-provisioning en koppelvenster | **GO virtueel** voor SRP en requestgate. **NO-GO productie** voor algemeen beheer. | De SRP-uitkomst, standaard gesloten Pair Setup, handmatig sluiten en behoud van een secure sessie zijn getoetst. HTTPS-beheer en de fysieke codeoverdracht staan open. |
| Outlet en RF | **NO-GO** voor RF | Geen protocolprovenance waarmee een losse geautoriseerde On-write veilig aan gebruikersintentie kan worden gekoppeld. |
