# Bounce Encoder: instalacja i konfiguracja

Bounce Encoder to osobny program Windows, który odbiera strumienie **AES67**, sumuje je w sygnał stacji i wysyła do serwerów **Icecast** w wybranych kodekach (MP3, AAC-LC, HE-AAC, HE-AACv2, FLAC). Obsługuje do 16 stacji naraz. Od wersji 1.1 każda stacja może mieć własny **processing Stereo Tool** (Thimeo): kompresję, limiter, AGC i resztę toru z presetu Stereo Tool (rozdział 11). Bez processingu stacja wysyła swój miks bez zmian. Od wersji 1.2 stacja może też nadawać swój gotowy sygnał jako strumień **AES67** do sieci AoIP, np. do nadajnika FM albo kodeka linku (rozdział 12). Od wersji 1.3 panel ma też publiczny **ekran mierników** wybranych wejść i wyjść stacji, np. na monitor w studiu (rozdział 13). Od wersji 1.4 stacja może odbierać strumień **Icecast** jako drugie źródło (główne albo zapasowe, z automatycznym przełączaniem; rozdział 7), processing wybiera, które źródło przetwarza (rozdział 11), a całą konfigurację można **wyeksportować i zaimportować** (rozdział 4). Od wersji 1.5 enkoder może też **nadawać zegar PTP** (rola „automatyczna” albo „preferowany master”, rozdział 4) i wysyłać strumienie Icecast przez **wybraną kartę sieciową** (rozdział 4). Od wersji 1.6 processing można włączyć **dla wybranych wejść**: dowolnej kombinacji AES 1, AES 2, AES 3 i wejścia Icecast (rozdział 11). Bounce Encoder nie wysyła metadanych ani RDS.

```
AES67 ─► wejście 1 (gain, opóźnienie) ─┐
AES67 ─► wejście 2 (gain, opóźnienie) ─┼─► miks AES67 ─┐
AES67 ─► wejście 3 (gain, opóźnienie) ─┘               ├─► źródło stacji ─► [Stereo Tool]
Icecast ─► wejście Icecast (rozdział 7) ───────────────┘   (główne/zapasowe)  (opcjonalnie)
                                                                       │
   ┌───────────────────────────────────────────────────────────────────┘
   ├─► strumień 1: gain → resampler → kodek → Icecast
   ├─► strumień 2: …
   ├─► … (do 8 strumieni)
   └─► wyjście AES67 (opcjonalne): L24 48 kHz stereo → multicast (rozdział 12)
```

Strumienie i wyjście AES67 dostają ten sam sygnał: wejścia wybrane do processingu po Stereo Tool, pozostałe obok niego, a bez processingu stacji sam miks (rozdział 11).

BounceAES Master (sterownik ASIO) i Bounce Encoder to dwa niezależne programy. Mogą działać na jednym komputerze: panel BounceAES Master ma port 8067, panel Bounce Encoder port 8070.

## 1. Wymagania

- Windows 10 lub 11, **64-bit**.
- Karta sieciowa podłączona do sieci AoIP (najlepiej osobna, w VLAN-ie AoIP), a na przełączniku IGMP snooping z querierem.
- Zegar PTPv2 w sieci (Orban, Omnia, konsola, BounceAES Master w roli mastera albo sam enkoder w roli „preferowany master”, rozdział 15), w tej samej domenie co źródła. Bez zsynchronizowanego PTP Bounce Encoder odbiera tylko źródła, które liczą czas tym samym zegarem co on, w praktyce prawie żadne (rozdział 15).
- Dostęp do serwera Icecast 2.4 (albo nowszego) z hasłem źródła.
- Dla wejścia Icecast stacji (rozdział 7): adres `http://` strumienia (MP3, AAC albo FLAC w Ogg) dostępny z komputera enkodera; HTTPS nie jest obsługiwane.
- Dla wyjścia AES67 stacji (rozdział 12): zegar PTP zsynchronizowany co najmniej raz od startu usługi i przełącznik przenoszący multicast (IGMP snooping z querierem); odbiornik (nadajnik, kodek linku, Axia, Orban) z opóźnieniem linku co najmniej 3 × czas pakietu.
- Dla stacji z processingiem Stereo Tool: klucz licencji Stereo Tool na każdą taką stację, około jednego rdzenia procesora i 600 MB pamięci na stację (rozdział 11).

## 2. Instalacja

1. Uruchom `BounceEncoder-setup.exe` i potwierdź uprawnienia administratora.
2. Instalator:
   - kopiuje pliki do `C:\Program Files\Bounce Encoder`, razem z bibliotekami kodeków `libmp3lame.dll` (MP3) i `libfdk-aac-2.dll` (AAC) oraz (pełny instalator) biblioteką Stereo Tool `libStereoTool_64.dll` (processing, około 117 MB). Instalator zbudowany automatycznie na GitHubie nie zawiera biblioteki Stereo Tool (rozdział 11, „Instalator bez Stereo Tool”). Program ładuje te biblioteki **tylko ze swojego folderu**. Folder spoza `Program Files` (nowy, pusty albo z poprzednią instalacją) dostaje takie same uprawnienia jak `Program Files`: administratorzy i SYSTEM pełna kontrola, Użytkownicy tylko odczyt i uruchamianie, bez dziedziczenia, bo usługa działa jako SYSTEM i nikt inny nie może podmienić jej plików. Uprawnień istniejącego folderu, w którym są już inne pliki (a nie ma Bounce Encodera), instalator nie zmienia (ostrzega). Jeśli ustawienie uprawnień się nie uda, instalator też ostrzega. Katalog główny dysku nie może być folderem programu;
   - instaluje usługę **Bounce Encoder** (`BounceEncoder`): start automatyczny razem z Windows, restart po awarii po 5 s;
   - rejestruje źródło **Bounce Encoder** w Dzienniku zdarzeń Windows;
   - dodaje **dwie** reguły zapory przychodzące dla programu `BounceEncoder.exe`, obie we **wszystkich profilach sieci**:
     - **Bounce Encoder (AoIP UDP)**: protokół UDP, **bez ograniczenia adresu nadawcy**. Przepuszcza odbiór AES67 (RTP), PTP 319/320 i SAP 9875. UDP jest otwarte tylko dla programu `BounceEncoder.exe` i, na Windows, tylko na karcie AoIP, z którą są związane gniazda (rozdział 15): inne karty komputera tych pakietów nie odbierają;
     - **Bounce Encoder (panel TCP)**: protokół TCP, z dowolnego adresu. Przepuszcza panel (port 8070). Zapora go nie zawęża: zawęża go adres, na którym panel nasłuchuje (rozdział 4; domyślnie karta sieciowa Icecast i `127.0.0.1`).

     Reguły dotyczą tylko tego programu i nie otwierają portów dla innych. **Profile sieci zostają „wszystkie”**, bo Windows zwykle klasyfikuje sieci AoIP jako „Publiczna”, a bez tego odbiór AES67 by nie działał. Wyjście AES67 (rozdział 12) potrzebuje tylko ruchu wychodzącego multicast (UDP 5004 na adres grupy i SAP 9875), więc nie dokłada żadnych portów przychodzących. Przy aktualizacji z 1.6.0 instalator usuwa starą, pojedynczą regułę „Bounce Encoder” (każdy protokół, każdy adres). Każdą z dwóch nowych reguł dodaje tylko wtedy, gdy jej jeszcze nie ma; istniejącej poprawia wyłącznie ścieżkę programu i włącza ją, więc reszta jej ustawień (np. własne zmiany w `wf.msc`) zostaje przy kolejnych aktualizacjach. Deinstalator usuwa wszystkie trzy nazwy;
   - zakłada folder `C:\ProgramData\Bounce Encoder` z uprawnieniami **tylko dla administratorów i usługi** (SYSTEM), bo `config.json` zawiera hasła strumieni i skrót hasła panelu. Podfolder `public` mogą czytać wszyscy użytkownicy: jest w nim tylko `panel.json` (adres i port panelu dla ikony w zasobniku);
   - dodaje ikonę w zasobniku do autostartu (przy każdym logowaniu);
   - tworzy skrót **Bounce Encoder** na pulpicie i w menu Start (uruchamia ikonę w zasobniku i otwiera panel) oraz w menu Start *Panel Bounce Encoder* (otwiera tylko panel), *Instrukcja* i *Odinstaluj Bounce Encoder*.
3. Pasek zadań: Windows nie pozwala instalatorom przypinać programów. Kliknij prawym przyciskiem skrót na pulpicie → *Pokaż więcej opcji* → *Przypnij do paska zadań*.

**Źródła w innych podsieciach.** Reguła UDP nie ogranicza adresu nadawcy, więc źródło AES67 albo master PTP w **innej podsieci** niż karta AoIP (inne adresowanie na tym samym przełączniku, np. urządzenie z adresem 169.254.x.x albo węzły w innej sieci /24) jest odbierane tak samo jak źródło z podsieci karty: multicast nie potrzebuje routingu. Nie trzeba dopisywać żadnego wyjątku w zaporze. Źródło za routerem dociera tylko wtedy, gdy router przekazuje multicast. Zawężenie dla UDP robi wiązanie gniazd z kartą AoIP (Windows, rozdział 15), a nie zapora.

Pliki w `C:\ProgramData\Bounce Encoder\`:

| Plik | Zawartość |
|---|---|
| `config.json` | stacje, wejścia, wejście Icecast, strumienie z hasłami Icecast, ustawienia wspólne, skrót hasła panelu |
| `logs\bounce-encoder.log` | log usługi (5 plików po 10 MB, najstarszy jest usuwany) |
| `public\panel.json` | adres i port panelu dla ikony w zasobniku (bez danych poufnych), zapisywany przy każdym starcie usługi |
| `stereotool\presets\*.sts` | presety Stereo Tool wgrane w panelu albo zapisane przyciskiem „Zapisz jako preset…” (rozdział 11) |
| `stereotool\station-<id>\` | pliki Stereo Tool jednej stacji z processingiem (`<id>` to identyfikator stacji, np. `s3`); usuwane razem ze stacją |
| `config.json.bak-RRRRMMDD-GGMMSS` | kopia poprzedniej konfiguracji, którą usługa robi przy każdym imporcie (rozdział 4, „Eksport i import konfiguracji”). **Zawiera pełną konfigurację, także hasła i klucze**, i nie jest usuwana automatycznie: usuń ją ręcznie, gdy już niepotrzebna |
| `config.json.bad` | kopia pliku, którego nie dało się w całości wczytać (rozdział 16) |
| `running.marker` | znacznik pracy usługi: jest, dopóki usługa działa; usuwa go już początek zatrzymania usługi (także gdy Windows przy restarcie nie czeka na koniec zatrzymania). Zostaje po awarii albo zabiciu procesu; wtedy następny start uruchamia stacje bez processingu (rozdział 11, „Po awarii usługi”) |

Ostrzeżenia i błędy trafiają też do Dziennika zdarzeń Windows (Aplikacja, źródło „Bounce Encoder”).

**Uprawnienia folderu ustawione ręcznie.** Jeśli instalator zgłosił, że nie mógł ustawić uprawnień, albo folder powstał bez instalatora (np. założył go inny użytkownik), zatrzymaj usługę i uruchom w PowerShellu jako administrator:

```powershell
$d = 'C:\ProgramData\Bounce Encoder'
takeown /F $d /A
icacls $d /setowner '*S-1-5-32-544' /T /C /Q
$a = New-Object System.Security.AccessControl.DirectorySecurity
$a.SetSecurityDescriptorSddlForm('D:PAI(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)', 'Access')
(Get-Item -LiteralPath $d).SetAccessControl($a)
icacls "$d\*" /reset /T /C /Q
New-Item -ItemType Directory -Force "$d\public" | Out-Null
icacls "$d\public" /grant:r '*S-1-5-32-545:(OI)(CI)RX'
```

Kolejno:
1. Administratorzy przejmują folder i wszystko w nim (właściciel folderu może zawsze zmienić jego uprawnienia).
2. Folder dostaje jednym poleceniem docelowe uprawnienia (zapisywana jest tylko lista uprawnień, bez właściciela): tylko Administratorzy (`BA`) i SYSTEM (`SY`), pełna kontrola dziedziczona przez wszystko w środku, bez dziedziczenia z `C:\ProgramData`. Folder ani na chwilę nie dziedziczy dostępu Użytkowników z `C:\ProgramData`.
3. Wszystko w folderze traci uprawnienia dodane ręcznie i dziedziczy tylko te z punktu 2.
4. Podfolder `public` dostaje odczyt dla Użytkowników.

`*S-1-5-32-544` to Administratorzy, `*S-1-5-32-545` to Użytkownicy (identyfikatory działają w każdej wersji językowej Windows). Instalator robi to samo przy każdej instalacji i aktualizacji. Folder `stereotool` i wszystko w nim dziedziczy te same uprawnienia (tylko administratorzy i SYSTEM). Jeśli folder zniknie (np. ktoś go usunął), usługa przy starcie zakłada go od razu z tymi samymi uprawnieniami (i `public` z odczytem dla Użytkowników), nigdy z uprawnieniami odziedziczonymi z `C:\ProgramData`.

## 3. Pierwsze uruchomienie panelu

1. Kliknij dwukrotnie ikonę Bounce Encoder w zasobniku albo skrót na pulpicie. Możesz też otworzyć `http://127.0.0.1:8070` w przeglądarce na tym komputerze.
2. Ustaw hasło panelu (co najmniej 8 znaków). Pierwsze hasło można ustawić **tylko z tego komputera**, w panelu otwartym pod adresem `http://127.0.0.1:8070` albo `http://localhost:8070` (nie przez nazwę komputera ani jego adres w sieci: to chroni przed stronami WWW, które podszywają się pod adres tego komputera). W innym przypadku panel pokaże tylko tę informację.
3. Potem panel jest dostępny również z innych komputerów w sieci karty Icecast pod `http://<adres-karty-icecast>:8070`, po zalogowaniu (domyślny adres panelu, rozdział 4; zobacz też „Adres panelu”: przy karcie Icecast „automatycznie” panel jest tylko na tym komputerze). Jeśli panel ma być dostępny spoza sieci firmowej, wystaw go przez odwrotne proxy z HTTPS. Proxy na tym samym komputerze sprawia, że dla usługi każde żądanie przychodzi z tego komputera: pierwsze hasło dałoby się wtedy ustawić z zewnątrz (ustaw je przed uruchomieniem proxy), a nieudane logowania wszystkich klientów liczą się razem, więc blokada po błędnych hasłach dotyczy wszystkich naraz.
4. Otwórz **Ustawienia…** (rozdział 4) i wybierz kartę sieciową AoIP.

**Zmień hasło** (u góry panelu) zmienia hasło. Inne otwarte panele, także na innych komputerach, trzeba wtedy zalogować ponownie.

**Zapomniane hasło.**
1. Zatrzymaj usługę (`services.msc` → Bounce Encoder → Zatrzymaj).
2. Jako administrator otwórz `C:\ProgramData\Bounce Encoder\config.json` w Notatniku. Zmień wartość `"password_hash"` na `""` i zapisz. Pierwsze hasło przyjmuje tylko połączenie z adresu `127.0.0.1`. Od 1.7.0 panel **zawsze** nasłuchuje także na `127.0.0.1`, więc nie trzeba już zmieniać `"http_bind"` (w 1.6.0 i starszych trzeba było).
3. Uruchom usługę, otwórz `http://127.0.0.1:8070` na tym komputerze i ustaw nowe hasło.

Stacje, strumienie i adres panelu zostają bez zmian.

Ikona w zasobniku ma litery **BE** (BounceAES Master: **BA**) i kolorową kropkę w prawym dolnym rogu:

| Kolor | Znaczenie |
|---|---|
| zielony | usługa działa, każdy włączony strumień nadaje i każde włączone wejście ma sygnał |
| żółty | usługa działa, ale któryś strumień nie nadaje albo któreś wejście nie ma sygnału |
| czerwony | usługa nie odpowiada |

Podpowiedź ikony pokazuje liczbę nadających strumieni, wejść z sygnałem i stan PTP. Menu ikony ma pozycje *Otwórz panel*, *Statystyki* i *Zakończ*. *Zakończ* zamyka tylko ikonę: usługa i strumienie działają dalej.

## 4. Ustawienia wspólne (przycisk „Ustawienia…”)

![Okno Ustawienia: sekcja Sieć i zegar PTP (karta sieciowa AoIP, domena, rola i priorytety PTP, karta sieciowa Icecast), port i adres panelu, domyślny klucz i port bazowy Stereo Tool](images/encoder/ustawienia.png)

| Pole | Opis |
|---|---|
| Sieć i zegar PTP | sekcja z kartą AoIP, domeną i rolą PTP, priorytetami i kartą Icecast (opis niżej) |
| Adres panelu | lista wyboru. Pierwsza opcja, **karta sieciowa Icecast** (domyślna w nowej konfiguracji): panel nasłuchuje na adresie karty wybranej w polu **Karta sieciowa Icecast**, czyli w sieci administracyjnej (serwerowej), a nie w sieci AoIP. Dalej: **wszystkie karty sieciowe (0.0.0.0)**, **tylko ten komputer (127.0.0.1)** i **inny adres** (pole tekstowe na adres IPv4, np. adres jednej z kart komputera; panel jest wtedy tylko w tej sieci). **Panel zawsze nasłuchuje dodatkowo na `127.0.0.1`**, więc ikona w zasobniku, skrót *Panel Bounce Encoder* i panel na tym komputerze działają zawsze (niżej) |
| Port panelu | domyślnie 8070 |
| Domyślny klucz licencji Stereo Tool | klucz używany przez stacje z processingiem, które nie mają własnego klucza (rozdział 11). Pole jak hasło: zapisany klucz nigdy nie jest wyświetlany, puste pole oznacza „bez zmian”, **Usuń klucz** go kasuje |
| Port bazowy interfejsu WWW Stereo Tool | domyślnie 8100. Stacja z processingiem dostaje port bazowy + swój numer (0–15), więc porty 8100–8115. Interfejs nasłuchuje zawsze tylko na `127.0.0.1`. Zmiana uruchamia od nowa Stereo Tool stacji, których port się zmienia (kilka sekund bez processingu) |
| Poziom odniesienia mierników (0 na skali) | poziom w dBFS, który na ekranie mierników jest zerem skali: od −24 do 0, domyślnie −9 (rozdział 13) |
| Konfiguracja | przyciski **Eksportuj konfigurację…** i **Importuj konfigurację…** (niżej) |

**Adres panelu.**
- **karta sieciowa Icecast** (domyślnie przy nowej konfiguracji): panel nasłuchuje na adresie karty wybranej w polu **Karta sieciowa Icecast** (niżej). Domyślnie jest to więc sieć, w której enkoder łączy się z serwerem Icecast, czyli zwykle sieć administracyjna. Z sieci AoIP panel nie jest osiągalny, chyba że karta Icecast jest tą samą kartą co AoIP.
- **Panel zawsze nasłuchuje także na `127.0.0.1`**, jakikolwiek jest adres panelu. Dzięki temu ikona w zasobniku, skrót *Panel Bounce Encoder*, ostatnia strona instalatora (`http://127.0.0.1:8070`) i pierwsze ustawienie hasła (rozdział 3) działają zawsze na tym komputerze. Przy adresie `127.0.0.1` jest jeden nasłuch.
- **Karta Icecast „automatycznie (system)”:** nie ma adresu, na którym można nasłuchiwać, więc panel jest **tylko na `127.0.0.1`**. Panel pokazuje wtedy pod listą ostrzeżenie: „Panel będzie dostępny tylko na tym komputerze (127.0.0.1), dopóki nie wybierzesz karty sieciowej Icecast.” Usługa zapisuje to także w logu przy starcie: „Panel: karta sieciowa Icecast jest ustawiona na „automatycznie”, więc panel jest dostępny tylko na tym komputerze (127.0.0.1). Wybierz kartę sieciową Icecast w Ustawieniach.” Żeby otworzyć panel z innego komputera, wybierz kartę Icecast (albo inny adres panelu).
- **Wybrana karta Icecast, której teraz nie ma na komputerze** (np. rozłączona przy starcie usługi): panel jest na `127.0.0.1`, a w logu jest wpis „Panel: adres … nie jest teraz dostępny na tym komputerze (karta sieciowa nie jest podłączona?). Panel działa pod 127.0.0.1, ponawiam próbę co kilka sekund.” Usługa ponawia próbę **co 5 sekund**. Gdy karta wróci, panel zaczyna działać także na jej adresie, bez restartu usługi. Pod listą „Adres panelu” jest wtedy informacja, na jakim adresie panel czeka.
- **Zmiana karty Icecast przesuwa panel** (przy adresie panelu „karta sieciowa Icecast”). Panel nie zmienia adresu w trakcie pracy. Po zapisie pokazuje komunikat „Nowy adres panelu (127.0.0.1:8070 i adres-karty:8070) zadziała po ponownym uruchomieniu usługi”, a nowy adres działa po ponownym uruchomieniu usługi (`services.msc` → Bounce Encoder → Uruchom ponownie). Do tego czasu panel jest pod starym adresem i pod `127.0.0.1`. Pod listą „Adres panelu” panel pokazuje zawsze, gdzie działa teraz („Teraz panel działa pod: …”).
- **Aktualizacja z 1.6.0 i starszych.** Zapisany adres panelu `0.0.0.0` przy wybranej karcie Icecast zmienia się przy starcie usługi na **kartę sieciową Icecast** (panel przestaje być widoczny z sieci AoIP; w logu jest wpis „Adres panelu: dotychczasowe „0.0.0.0” zamieniono na „karta sieciowa Icecast” (adres); panel zawsze działa też pod 127.0.0.1”). Zmiana jest na razie tylko w pamięci usługi: **do `config.json` trafia dopiero przy pierwszym zapisie w Ustawieniach…**, a do tego czasu wpis w logu powtarza się przy każdym starcie. Przy karcie Icecast „automatycznie” `0.0.0.0` zostaje bez zmian: panel dalej jest dostępny ze wszystkich kart, więc nikt nie traci dostępu; ustaw kartę Icecast i adres panelu, gdy chcesz go zawęzić. Adres `127.0.0.1` i adres konkretnej karty zostają takie, jakie były.
- **Zapis w `config.json`.** Adres panelu to dwa pola. `http_bind` jest zawsze zwykłym adresem IPv4: adresem karty Icecast przy wyborze „karta sieciowa Icecast” (albo `127.0.0.1`, gdy karta jest „automatycznie”), a przy pozostałych wyborach wpisanym adresem. Wartość logiczna `http_bind_icecast` (`true` w nowej konfiguracji) mówi, że wybrano „kartę sieciową Icecast”. Dzięki temu 1.6.0 po powrocie odczyta plik bez zmian (rozdział 19). Plik ze starszej wersji, który nie ma klucza `http_bind_icecast`, jest przy odczycie migrowany jak wyżej (w pamięci, plik zmienia się przy pierwszym zapisie w Ustawieniach…); plik, który ten klucz ma, nigdy nie jest migrowany (świadome `0.0.0.0` przy wybranej karcie zostaje). Skrypt albo stary klient, który ustawia przez API samo `http_bind` (bez `http_bind_icecast`), wyłącza wybór „karta sieciowa Icecast” i dostaje dokładnie ten adres.
- Eksport i import niosą te dwa pola (import: niżej).

Adres i port panelu zmieniają się po ponownym uruchomieniu usługi (`services.msc` → Bounce Encoder → Uruchom ponownie). Ikona w zasobniku i skrót *Panel Bounce Encoder* w menu Start same odczytają nowy adres (z `public\panel.json`). Link na ostatniej stronie instalatora prowadzi zawsze do `http://127.0.0.1:8070`.

**Zalecenie:** zostaw adres panelu na **karcie sieciowej Icecast** i wybierz jako nią kartę sieci administracyjnej (biurowej): ta sieć jest wtedy siecią administracyjną, a panel nie jest widoczny z sieci AoIP. Nie ustawiaj `0.0.0.0` bez potrzeby. Panel ma logowanie, ale powinien być dostępny tylko z zaufanej sieci (rozdział 17).

### Sieć i zegar PTP

Sekcja **Sieć i zegar PTP** w oknie **Ustawienia…** zbiera ustawienia karty sieciowej i zegara:

| Pole | Opis |
|---|---|
| Karta sieciowa AoIP | karta, na której usługa odbiera strumienie AES67, nadaje wyjścia AES67 i obsługuje zegar PTP. Opcja **automatycznie (pierwsza karta z adresem IPv4)** wybiera pierwszą aktywną kartę i sprawdza ją co około 2 s: jeśli karta dostanie adres dopiero po starcie usługi albo go zmieni, wejścia i PTP same przechodzą na nowy adres (strumienie nadają dalej). Przy kilku kartach wybierz właściwą ręcznie. Na Windows gniazda UDP wejść AES67, PTP (319/320) i SAP (9875) są związane z adresem tej karty: pakiety z innych kart do nich nie docierają (rozdział 15). Zmiana działa od razu |
| Domena PTP | taka jak w grandmasterze (w SDP z Orbana: `a=clock-domain:PTPv2 0`). Zmiana działa od razu |
| Rola PTP | kto w sieci nadaje zegar: **tylko slave**, **automatyczna** albo **preferowany master** (niżej). Domyślnie **tylko slave**. Pod listą panel pokazuje krótką podpowiedź do wybranej roli. Zmiana działa od razu, bez restartu usługi |
| Priorytet PTP 1 | 0–255, domyślnie 250. Im niższy, tym ważniejszy zegar. Pole jest nieaktywne w roli **tylko slave**. Po przełączeniu roli na **preferowany master** panel sam zmienia 250 na 100 (a po powrocie na **automatyczną** z 100 na 250), jeśli wartości wcześniej nie zmieniono ręcznie, tak jak w BounceAES Master. Przejście z **preferowanego mastera** na **tylko slave** zostawia 100 (slave nie nadaje zegara). Puste albo błędne pole dostaje wartość domyślną roli (250, dla **preferowanego mastera** 100), nigdy 0 |
| Priorytet PTP 2 | 0–255, domyślnie 128. Im niższy, tym ważniejszy zegar. Pole jest nieaktywne w roli **tylko slave**. Rozstrzyga dopiero wtedy, gdy Priorytet 1, klasa i dokładność zegara są równe |
| Karta sieciowa Icecast | karta, z której enkoder łączy się z serwerami Icecast (niżej). Pierwsza opcja listy to „automatycznie (system)”, domyślna |

**Role PTP:**
- **tylko slave** (domyślna i zalecana): komputer tylko podąża za zegarem z sieci i **nigdy go nie nadaje**. Wybierz ją zawsze wtedy, gdy masterem sieci ma być Orban, Omnia albo konsola. Konfiguracje z wersji 1.4 mają tę rolę, więc po aktualizacji nic się nie zmienia.
- **automatyczna**: komputer słucha sieci i **zostaje masterem tylko wtedy, gdy nie ma w niej lepszego zegara**. Jeśli w sieci jest Orban (albo inny master z lepszymi parametrami), enkoder ustępuje i jest slave'em. Gdy tamten zegar zniknie, enkoder może przejąć rolę mastera po kilku sekundach, a gdy wróci, oddaje ją. **Uwaga:** zaraz po starcie usługi enkoder czeka na ogłoszenie mastera około 3 s. Jeśli master w sieci ogłasza się rzadziej niż co 3 s, enkoder w tej roli może na krótko zostać masterem po każdym starcie, a potem oddać rolę, gdy ogłoszenie dojdzie (zegar wyjść AES67 wykona wtedy jedną korektę skokową).
- **preferowany master**: komputer **zgłasza się jako master i ma wygrać z innymi zegarami**, jeśli jego priorytety są lepsze. Ta rola jest dla sieci bez sprzętowego grandmastera, a w sieci ma być jeden taki komputer. Role **automatyczna** i **preferowany master** używają tego samego algorytmu: różni je tylko wartość startowa Priorytetu PTP 1, którą panel ustawia przy wyborze roli (**preferowany master** zaczyna od Priorytetu 1 równego 100, **automatyczna** od 250). Rola **preferowany master** z Priorytetem 1 równym 250 zachowuje się tak samo jak **automatyczna**.

**Priorytet PTP 1 i 2.** Urządzenia w sieci porównują ogłoszenia zegarów (algorytm BMCA, *Best Master Clock Algorithm*) i grandmasterem zostaje zegar z **niższym** priorytetem: najpierw porównywany jest Priorytet 1, potem klasa i dokładność zegara, potem Priorytet 2, a na końcu identyfikator zegara. Sprzęt AoIP (Orban, Omnia, konsole) zwykle ma priorytet 128 — sprawdź w ustawieniach urządzenia. Komputer z domyślnym Priorytetem 1 równym 250 przegrywa wtedy z takim sprzętem, a priorytet niższy niż 128 wygrywa. Priorytety działają tylko w rolach „automatyczna” i „preferowany master”.

**Uwaga:** gdy rola nie jest „tylko slave”, panel pokazuje pod polami priorytetów ostrzeżenie: „Jeśli masterem zegara w sieci ma być Orban, zostaw „tylko slave” — inaczej enkoder może przejąć zegar całej sieci.” Gdy karta sieciowa AoIP jest ustawiona na „automatycznie”, ostrzeżenie dodaje zdanie: „Wybierz kartę sieciową AoIP ręcznie.” (na komputerze z kilkoma kartami pierwsza znaleziona karta może być siecią biurową, a master zegara nadawałby wtedy w niewłaściwej sieci). Podpowiedzi pod listą roli: „Komputer nigdy nie nadaje zegara PTP.” (tylko slave), „Komputer zostaje masterem tylko wtedy, gdy w sieci nie ma lepszego zegara.” (automatyczna), „Uwaga: komputer może przejąć zegar całej sieci AoIP.” (preferowany master). **Zła rola albo zbyt niski priorytet może przejąć zegar całej sieci AoIP**: wszystkie odbiorniki przejdą wtedy na zegar komputera z Windows (mniej dokładny niż sprzęt) i na antenie mogą pojawić się trzaski albo przerwy. Jeśli masterem ma być Orban, zostaw **tylko slave**. Nie zmieniaj roli ani priorytetów na działającej sieci antenowej bez uzgodnienia z obsługą sieci. Rolę i priorytety przetestuj najpierw na odizolowanej sieci próbnej.

Gdy komputer jest masterem, wyjścia AES67 mogą nadawać (zegar liczy się jako zsynchronizowany), a **Statystyki → Zegar PTP** i pasek stanu pokazują rolę oraz to, że ten komputer jest masterem (rozdział 15).

**Karta sieciowa Icecast.**
- **automatycznie (system)** (domyślnie): system sam wybiera kartę po swojej tablicy tras, tak jak w wersji 1.4. Przy jednej karcie to wystarczy.
- **Wybrana karta** (lista kart komputera w postaci „adres IPv4 · nazwa karty”, zapisywana jako jej adres IP; panel podpowiada: „Połączenia do serwerów Icecast i wejście Icecast wychodzą z tej karty; karta musi mieć trasę do serwera.”): strumienie Icecast stacji i wejście Icecast łączą się z serwerem **z adresu tej karty**. Użyj tego, gdy komputer ma osobną kartę AoIP bez dostępu do Internetu i drugą kartę do sieci z serwerem Icecast (albo gdy serwer jest dostępny tylko z jednej z kart).
- Wybrana karta **musi mieć trasę (bramę) do serwera Icecast**. Ruch do Icecasta nie pójdzie przez inną kartę.
- Gdy karty nie ma w komputerze (rozłączona, wyłączona, zmieniony adres), strumień i wejście Icecast zgłaszają błąd **„karta sieciowa Icecast niedostępna (adres …)”** i ponawiają próbę jak przy każdym innym błędzie połączenia (1, 2, 5, potem co 10 s). Po powrocie karty łączą się same.
- Zapis adresu, którego nie ma na tym komputerze, usługa odrzuca komunikatem „Karta sieciowa Icecast: adresu … nie ma na tym komputerze — wybierz kartę z listy albo „automatycznie””, widocznym w dolnej części okna Ustawień. Adres, który już jest zapisany, nie jest sprawdzany ponownie, więc karta, która zniknęła później, nie blokuje zapisu innych ustawień. Jeśli zapisanej karty nie ma teraz na komputerze, lista pokazuje ją jako „… (obecne ustawienie)”.
- Zmiana karty Icecast **łączy od nowa** strumienie Icecast i wejście Icecast (krótka przerwa w odbiorniku). **Wejścia i wyjścia AES67 oraz PTP nie są ruszane.** Przy adresie panelu „karta sieciowa Icecast” zmiana karty przesuwa też panel (opis wyżej, „Adres panelu”).

### Eksport i import konfiguracji

Cała konfiguracja (wszystkie stacje i ustawienia wspólne) może trafić do jednego pliku JSON i wrócić z niego, np. żeby przenieść ustawienia na drugi komputer z Bounce Encoderem albo mieć kopię przed większą zmianą. Przyciski są w oknie **Ustawienia…**, w polu **Konfiguracja**.

**Eksport.** **Eksportuj konfigurację…** otwiera okno z opcją **Razem z hasłami i kluczami** (domyślnie wyłączoną) i przyciskiem **Pobierz plik**. Przeglądarka zapisuje plik `bounce-encoder-<nazwa komputera>-<RRRR-MM-DD>.json`.
- **Bez tej opcji** plik nie zawiera haseł strumieni Icecast, hasła wejścia Icecast ani kluczy licencji Stereo Tool (kluczy stacji i domyślnego). Taki plik jest bezpieczniejszy do przesłania, a po imporcie hasła i klucze trzeba wpisać na nowym komputerze (niżej).
- **Adres wejścia Icecast bez zapytania.** Adres po znaku `?` (np. `?token=…`) często jest tokenem dostępu, więc eksport bez tej opcji zapisuje adres tylko do tego znaku (`http://serwer:8000/live` zamiast `http://serwer:8000/live?token=…`). Po imporcie takiego pliku dopisz zapytanie w adresie wejścia. Eksport z opcją **Razem z hasłami i kluczami** zostawia adres bez zmian. Nazwę użytkownika i hasło wpisuj w osobne pola wejścia, a nie w adres.
- **Z tą opcją** plik zawiera te hasła i klucze. Panel ostrzega: „Plik będzie zawierał hasła do serwerów Icecast i klucze licencji Stereo Tool. Chroń go jak hasło.” Nie wysyłaj go e-mailem ani nie zostawiaj w ogólnodostępnym folderze.
- **Hasło do panelu nigdy nie trafia do pliku** (ani jego skrót), tak samo jak wewnętrzny licznik numerów stacji.
- **Wybór wejść do processingu** (pole **Przetwarzaj**, rozdział 11) jest w pliku przy każdym wejściu (klucz `processing`) i wraca przy imporcie. Plik z 1.5 albo starszy, bez tego klucza, dostaje ten wybór z dawnego przełącznika „wejścia AES67”: gdy był włączony, wszystkie wejścia AES są zaznaczone.

**Import.** **Importuj konfigurację…** pyta o plik (do 1 MB) i najpierw tylko go **sprawdza**: nic nie zostaje zapisane. Okno podglądu pokazuje:
- stacje dodane, zmienione i usunięte (po identyfikatorach stacji) albo „Stacje bez zmian.”;
- zmienione ustawienia wspólne (m.in. karta sieciowa Icecast). Gdy zmienia się adres lub port panelu (także przejście na „kartę sieciową Icecast” albo zmiana tej karty), podgląd ostrzega: „Zmienia się adres lub port panelu: nowy adres zadziała po ponownym uruchomieniu usługi, a panel pod starym adresem przestanie działać.” Gdy zmienia się karta sieciowa AoIP, ostrzega, że wejścia i PTP przejdą na nią od razu. **Rola PTP i priorytety PTP nie są importowane nigdy** (niżej);
- strumienie, które zostaną wyłączone z braku hasła;
- ostrzeżenia (niżej) i błędy pliku. Błąd (np. plik nie jest plikiem konfiguracji Bounce Encoder, albo stacja ma niepoprawne ustawienia) uniemożliwia import (przycisk **Importuj** znika).

**Importuj** zastępuje **całą** konfigurację tego komputera (nie ma importu pojedynczych stacji) i od razu ją stosuje, a **Anuluj** zamyka okno bez zmian. Po imporcie panel wczytuje konfigurację od nowa i podaje nazwę kopii.

**Kopia zapasowa.** Przed zapisem usługa kopiuje bieżący plik do `config.json.bak-<RRRRMMDD-GGMMSS>` w `C:\ProgramData\Bounce Encoder` (folderze tylko dla administratorów). **Kopia zawiera pełną konfigurację, także hasła i klucze, i usługa nigdy jej nie usuwa:** po sprawdzeniu, że import się udał, usuń kopię ręcznie. Żeby cofnąć import, zatrzymaj usługę, podmień `config.json` kopią i uruchom usługę.

**Hasła i klucze po imporcie:**
- hasło strumienia albo hasło wejścia Icecast, którego nie ma w pliku, jest uzupełniane z bieżącej konfiguracji, ale tylko dla tej samej stacji i strumienia (po identyfikatorach), gdy serwer (nazwa i port) się nie zmienił. Klucz Stereo Tool jest uzupełniany dla tej samej stacji (albo jako domyślny) bez względu na serwer;
- **włączony strumień nadal bez hasła jest importowany jako wyłączony**, a podgląd go wymienia. Wpisz hasło w edycji stacji i włącz strumień;
- stacja z processingiem, której po imporcie brakuje klucza licencji, jest importowana z processingiem **wyłączonym** i ostrzeżeniem (wpisz klucz i włącz processing);
- stacja, której preset Stereo Tool nie ma na tym komputerze, jest importowana z processingiem **wyłączonym** i ostrzeżeniem „brak presetu … na tym komputerze — wgraj go i włącz processing” (presety nie są w pliku eksportu; wgraj je w oknie **Presety Stereo Tool…**);
- **rola PTP i Priorytety PTP 1 i 2 zostają takie, jakie są na tym komputerze**, bez względu na zawartość pliku (plik z innego komputera nie może zrobić z tego enkodera mastera zegara sieci). Eksport zapisuje je w pliku, ale import ich nie przenosi. Gdy wartości z pliku się różnią, podgląd i wynik importu ostrzegają, np.: „Rola i priorytety PTP z pliku („preferowany master”, 100/128) nie zostały przeniesione — ten komputer zostaje „tylko slave” 250/128. Zmień je w Ustawieniach, jeśli trzeba.” Gdy wartości są takie same albo plik ich nie ma (plik z 1.4), ostrzeżenia nie ma;
- **karta sieciowa Icecast**, której adresu nie ma na tym komputerze (np. plik z innego komputera), **nie blokuje importu**: ustawienie wraca do „automatycznie (system)”, a podgląd ostrzega: „Karta sieciowa Icecast: adresu … nie ma na tym komputerze — zaimportowano wybór „automatycznie””. Wybierz właściwą kartę w Ustawieniach… po imporcie. Adres, który nie jest poprawnym adresem IPv4, jest błędem pliku i import się nie odbywa. To samo dotyczy adresu panelu „karta sieciowa Icecast”: gdy karty z pliku nie ma na tym komputerze, karta Icecast staje się „automatycznie”, więc po imporcie panel jest tylko na `127.0.0.1`, a podgląd ostrzega: „Panel będzie dostępny tylko na tym komputerze (127.0.0.1), dopóki nie wybierzesz karty sieciowej Icecast.”;
- wejście Icecast z użytkownikiem, ale bez hasła, jest importowane tak, jak jest, z ostrzeżeniem „wpisz je po imporcie”;
- **hasło do panelu zostaje bieżące**, bez względu na zawartość pliku.

Plik z wcześniejszej wersji (1.2, 1.3) wczyta się z domyślnymi wartościami nowych pól. Plik, który nie jest plikiem konfiguracji Bounce Encoder (nie ma listy stacji), jest odrzucany.

## 5. Stacje (zakładka Stacje)

![Lista stacji z miernikami wejść i strumieni](images/encoder/stacje.png)

Stacja to jeden sygnał (np. jeden program radiowy): do 3 wejść AES67, które są sumowane, opcjonalnie jedno wejście Icecast jako drugie źródło (rozdział 7) i do 8 strumieni Icecast z tym samym dźwiękiem w różnych kodekach albo na różnych serwerach. Bounce Encoder obsługuje do **16 stacji**.

Lista pokazuje dla każdej stacji:
- przełącznik włączenia: działa od razu, bez zapisywania. Wyłączona stacja rozłącza wszystkie swoje strumienie;
- stan („działa” i czas działania), miernik sygnału stacji i szczyt w dBFS;
- znaczek źródła: **Źródło: AES67** albo **Źródło: Icecast** (źródło, które gra) i, gdy stacja gra z zapasowego źródła, żółty znaczek **ZAPAS** (rozdział 7);
- wejścia: nazwa, adres strumienia AES67, gain i opóźnienie, miernik, stan („sygnał”, „brak sygnału” albo błąd);
- wejście Icecast (gdy włączone): adres, gain i opóźnienie, miernik i stan („łączy się…”, „gra: MP3 128 kb/s 44,1 kHz stereo”, „brak strumienia: …”; rozdział 7);
- strumienie: kodek, bitrate i częstotliwość, serwer i mountpoint, gain, miernik, stan (lampka **NA ANTENIE** z bitrate'em, „łączenie…”, komunikat błędu z rozdziału 10);
- processing (stacja z processingiem): stan Stereo Tool i zużycie procesora, np. „działa · CPU 12,3 %”, albo przyczyna, dla której stacja nadaje bez processingu (rozdział 11);
- wyjście AES67 (stacja z włączonym wyjściem): znaczek **Wyjście AES67** z kropką stanu: zielona (nadaje), żółta (czeka na zegar PTP, zegar podtrzymany, konflikt adresu), czerwona (błąd) (rozdział 12).

Przycisk **Presety Stereo Tool…** nad listą otwiera okno presetów (rozdział 11). **Dodaj stację** otwiera edytor nowej stacji. **Edytuj** otwiera edytor istniejącej, **Usuń** usuwa stację od razu (po potwierdzeniu) i rozłącza jej strumienie.

### Edycja stacji
Zakładka **Edycja stacji** ma pole wyboru stacji, nazwę, przełącznik „stacja włączona”, wejścia, wejście Icecast i źródło stacji (rozdział 7), processing (rozdział 11), wyjście AES67 (rozdział 12) i strumienie. Zmiany wysyła przycisk **Zapisz stację** na dole ekranu (**Odrzuć** je cofa). Zapis dotyczy tylko edytowanej stacji, inne stacje grają dalej bez przerwy. W edytowanej stacji od nowa łączą się tylko strumienie, które się zmieniły. Wyjątek: **zmiana nazwy stacji** łączy od nowa wszystkie jej włączone strumienie (nazwa stacji jest nazwą strumienia `Ice-Name` na serwerze), więc słuchacze usłyszą krótką przerwę; panel ostrzega o tym na pasku zapisu. Błędy (np. mountpoint bez „/”) panel pokazuje czerwonym kolorem przy polu i nic nie zapisuje, dopóki ich nie poprawisz.

Jeśli ktoś w tym czasie zmieni tę samą stację w innym panelu, panel zapyta przed zapisem, czy zastąpić tamte zmiany.

## 6. Wejścia AES67

![Edytor stacji: dwa wejścia AES67 z SDP, gainem i opóźnieniem](images/encoder/wejscia.png)

Każde wejście to jeden odbierany strumień AES67: L16 albo L24, 48 kHz, mono lub stereo, multicast. Wejścia stacji są sumowane, każde z własnym gainem.

| Pole | Opis |
|---|---|
| włączone | wyłączone wejście nie trafia do miksu (płynnie, rampa 5 ms) |
| SDP źródła | opis strumienia: wklej tekst SDP albo kliknij **Wczytaj plik SDP…** (plik `.sdp`, do 64 KB). Pod polem panel pokazuje odczytany adres, format, częstotliwość, kanały i ptime |
| Nazwa | nazwa wejścia w panelu; puste pole oznacza nazwę sesji z SDP |
| Gain wejścia | −60…+12 dB, co 0,5 dB. Zmiana jest płynna (rampa 5 ms) |
| Opóźnienie | 0–60 s, co 0,1 s: przesuń suwak albo wpisz wartość w pole obok |
| Opóźnienie odbioru | bufor na jitter sieci, w ms. Co najmniej ptime źródła + 1 ms (dla Orbana z ptime 1,333 ms: 2,334 ms), najwyżej 1000 ms. Domyślnie 5 ms |
| Na ekranie mierników | pokazuje poziom wejścia (przed gainem) na publicznym ekranie mierników, bez logowania (rozdział 13) |

Skąd wziąć SDP:
- **Orban Optimod**: w ustawieniach wyjścia AES67 (przycisk pobrania SDP). Przykład jest w folderze programu: `przyklad-orban.sdp`.
- **Konsola** albo inne urządzenie AES67: plik SDP strumienia z jego panelu.
- **BounceAES Master**: przycisk **SDP** przy wyjściu AoIP (*Kopiuj* albo *Pobierz plik .sdp*).

**Opóźnienie** przesuwa wejście w czasie, np. żeby zgrać studio z nadajnikiem albo dać czas na reakcję. Zmiana w trakcie pracy przechodzi płynnie (wyciszenie i podgłośnienie 5 ms, bez trzasku): zwiększenie opóźnienia wstawia ciszę o długości różnicy, zmniejszenie przeskakuje do przodu. Każde włączone wejście ma bufor na pełne 60 s (około 23 MB pamięci).

Jedno źródło (ten sam adres multicast, port i nadawca) może być tylko w jednym włączonym wejściu stacji: dwa takie wejścia zsumowałyby ten sam dźwięk dwa razy (+6 dB), więc panel nie zapisze takiej stacji.

Zmiana samego opóźnienia odbioru nie kasuje opóźnienia wejścia. Zmiana SDP to nowe źródło: bufor opóźnienia zaczyna się od ciszy.

Brak pakietów na wejściu oznacza ciszę, a nie przerwę w strumieniach: słuchacze słyszą ciszę, połączenia z Icecastem trwają. Stacja bez wejść też nadaje ciszę.

## 7. Źródło stacji i wejście Icecast

Od wersji 1.4 stacja ma dwa możliwe **źródła** sygnału:

- **Wejścia AES67**: miks wejść stacji (rozdział 6), jak w wersjach 1.0–1.3;
- **Wejście Icecast**: jeden strumień z serwera Icecast, który Bounce Encoder odbiera i dekoduje sam (bez zewnętrznych programów). Przydaje się jako zapas na wypadek awarii studia albo jako źródło programu z innego miejsca.

Źródło, które gra, trafia na **wszystkie wyjścia stacji**: strumienie Icecast (rozdział 8) i wyjście AES67 (rozdział 12). Stacja ma zawsze jedno główne źródło. Opcjonalnie stacja sama przechodzi na drugie źródło, gdy główne milknie (przełączanie awaryjne). Wejście Icecast jest domyślnie wyłączone, a stacje bez niego działają jak w 1.3.

### Wejście Icecast (Edycja stacji → Wejście Icecast)

Jedna stacja ma najwyżej jedno wejście Icecast. Nie jest ono miksowane z wejściami AES67: to osobne źródło, które zastępuje je na wyjściu albo je zastępuje przy awarii.

| Pole | Opis |
|---|---|
| włączone | wyłączone wejście nie łączy się z serwerem |
| Adres strumienia | `http://serwer:8000/radio.mp3`: serwer (nazwa albo adres IPv4), opcjonalny port (domyślnie 80), ścieżka (mountpoint), do 1024 bajtów. **Tylko `http://`**: adres `https://` panel odrzuca komunikatem „HTTPS nie jest obsługiwane”. Login i hasło wpisz w osobnych polach, nie w adresie |
| Użytkownik | opcjonalny; nie może zawierać znaku „:” |
| Hasło | opcjonalne; działa jak hasła strumieni (rozdział 8): panel go nie pokazuje, puste pole oznacza „bez zmian”, a po zmianie serwera albo portu trzeba je wpisać ponownie („po zmianie serwera wpisz hasło ponownie”) |
| Gain wejścia | −60…+12 dB, co 0,5 dB; zmiana płynna (rampa 5 ms) |
| Opóźnienie | 0–60 s, co 0,1 s, jak przy wejściu AES67 |
| Na ekranie mierników | pokazuje poziom wejścia Icecast (przed gainem) na ekranie mierników z podpisem „Icecast” (rozdział 13) |

Zapisz stację, żeby wejście zaczęło działać. Panel pokazuje jego **stan** w edycji stacji, na liście stacji i w Statystykach (rozdział 14):

| Stan | Znaczenie |
|---|---|
| łączy się… | trwa łączenie z serwerem |
| buforowanie… | połączenie działa, ale bufor (cel: 1 s dźwięku) jeszcze się napełnia albo opróżnił się po przerwie w strumieniu; nic jeszcze nie gra i wejście nie ma sygnału |
| gra: MP3 128 kb/s 44,1 kHz stereo | strumień gra; panel podaje kodek, bitrate (jeśli serwer go podał), częstotliwość i liczbę kanałów |
| brak strumienia: *przyczyna*, ponowne łączenie za *N* s | połączenie się nie udało albo się zerwało. Przyczyna to np. „serwer odpowiedział 404”, „błędny login (401)” (także 403), „nie znaleziono serwera …”, „serwer zamknął połączenie”, „brak danych od serwera przez 10 s”, „nieobsługiwany format: Ogg (nieobsługiwany kodek)” (Vorbis, Opus), „nieobsługiwany format: nieznany format” (np. AAC w MP4), „brak biblioteki MP3 (libmp3lame)…” albo „brak biblioteki AAC (libfdk-aac)…” |
| wyłączone, stacja wyłączona | wejście albo stacja jest wyłączona |

Sygnał wejścia Icecast to połączenie, które działa, i bufor, który nie jest pusty.

**Obsługiwane formaty:**
- **MP3** (`audio/mpeg`),
- **AAC-LC, HE-AAC, HE-AACv2** w ADTS (`audio/aac`, `audio/aacp`),
- **FLAC w Ogg** (`audio/ogg`, `application/ogg`).

Mono jest powielane na oba kanały, a przy więcej niż dwóch kanałach używane są dwa pierwsze. Program rozpoznaje format po nagłówku odpowiedzi i po pierwszych bajtach strumienia. Inne formaty dają stan błędu: Ogg Vorbis i Opus „nieobsługiwany format: Ogg (nieobsługiwany kodek)”, a np. AAC w MP4 „nieobsługiwany format: nieznany format”. Metadane ICY (tytuły utworów) są pomijane. Częstotliwości od 8000 do 192000 Hz są przeliczane na 48 kHz.

**Dekodowanie nie wymaga nowych bibliotek.** MP3 dekoduje ta sama biblioteka LAME (`libmp3lame.dll`), co koduje, a AAC ta sama `libfdk-aac-2.dll`; FLAC jest wkompilowany w program. Gdy brakuje jednej z bibliotek kodeków, tylko ten format jest niedostępny, a stan podaje przyczynę.

**Łączenie i ponawianie.** Bounce Encoder łączy się z serwerem protokołem HTTP (`GET`, z loginem Basic, gdy jest użytkownik). Po zerwaniu próbuje po 1, 2 i 5 s, potem co 10 s. Jeśli serwer przez 10 s nie przysyła danych, połączenie jest zrywane i ponawiane. Każde zerwanie działającego strumienia i powrót są w logu; to samo niepowodzenie łączenia jest wpisywane najwyżej co 10 min.

**Bufor i zegar.** Strumień z Internetu płynie we własnym tempie, a stacja według zegara PTP. Dlatego wejście Icecast ma bufor około **1 s** i stale, bardzo powoli dopasowuje tempo do zegara stacji (najwyżej ±500 ppm, czyli niesłyszalnie; ustala się w ciągu kilkudziesięciu minut od połączenia). Dźwięk z wejścia Icecast ma więc zwykle kilka sekund opóźnienia względem AES67 (opóźnienie serwera i bufory odtwarzacza). Gdy bufor się opróżni (np. awaria sieci), wejście milknie, a gdy bufor znowu ma 1 s, wraca płynnie. Gdy zrobi się większy niż 3 s, nadmiar jest odrzucany. Licznik **Przepełnienia** i **Niedobory** w Statystykach pokazuje, ile razy to się zdarzyło. Opóźnienia obu źródeł nie są wyrównywane, więc przełączenie to przejście między dwoma różnymi programami.

### Źródło stacji (Edycja stacji → Źródło stacji)

| Pole | Opis |
|---|---|
| Główne źródło | **Wejścia AES67** (domyślnie) albo **Wejście Icecast**. Drugie jest dostępne dopiero po włączeniu wejścia Icecast stacji |
| Przełączanie awaryjne | przełącznik, domyślnie wyłączony. Wymaga włączonego wejścia Icecast i co najmniej jednego włączonego wejścia AES67 |
| Próg ciszy | −80…−20 dBFS, domyślnie −50. Źródło o szczycie poniżej tego poziomu jest ciche |
| Czas ciszy | 2…120 s, domyślnie 10. Tak długa cisza głównego źródła przełącza stację na zapasowe |
| Czas powrotu | 2…600 s, domyślnie 10. Tak długo główne źródło musi działać bez przerwy, by stacja do niego wróciła |

**Jak działa przełączanie awaryjne.** Bounce Encoder sprawdza oba źródła co około 100 ms. Źródło ma „sygnał”, gdy wejścia AES67 dostają pakiety (liczy się pakiet z ostatnich 250 ms), a wejście Icecast ma połączenie i niepusty bufor. Źródło jest „dobre”, gdy ma sygnał i w czasie ciszy jego szczyt był powyżej progu. Gdy przełączanie jest włączone, stacja gra z głównego źródła, a to:
- **straci sygnał**: stacja przechodzi na zapasowe po około **2,4 s** (2 s bez sygnału, do tego okno 250 ms przy AES67 i krok sprawdzania co około 100 ms);
- **ma sygnał, ale jest ciche** (szczyt poniżej progu): stacja przechodzi po **czasie ciszy**;
- stacja przechodzi tylko wtedy, gdy zapasowe źródło jest dobre. Gdy oba źródła są złe, stacja gra z głównego; jeśli była już na zapasowym, wraca do głównego z przyczyną „brak sygnału na obu źródłach”.

Gdy stacja gra z zapasowego, a główne działa nieprzerwanie przez **czas powrotu**, wraca do głównego. Każda zmiana źródła jest w logu z przyczyną. Zmiana źródła wycisza stare i płynnie włącza nowe (rampa 5 ms): bez trzasku i bez powtórzonych próbek na żadnym wyjściu.

**Przyczyny na zapasie** (pokazywane tylko wtedy, gdy stacja gra z zapasowego źródła): „brak sygnału AES67”, „cisza na wejściach AES67”, „brak strumienia Icecast”, „cisza w strumieniu Icecast”.

**W panelu** lista stacji pokazuje znaczek **Źródło: AES67** albo **Źródło: Icecast** (źródło, które gra), a gdy stacja gra z zapasowego, dodatkowo żółty znaczek **ZAPAS** (w podpowiedzi przyczyna). Znaczek **Wyjście AES67** to osobny znaczek wyjścia AES67 stacji (rozdział 12). W edycji stacji pole stanu pod „Główne źródło” mówi, które źródło gra, np. „gra: wejście Icecast · na zapasie: brak sygnału AES67”.

### Processing a źródło

Stereo Tool stacji (rozdział 11) przetwarza wybrane wejścia: w sekcji Processing wiersz **Przetwarzaj:** ma jeden przełącznik na każde wejście AES (**AES 1 · nazwa**, **AES 2 · …**, **AES 3 · …**) i przełącznik **wejście Icecast**. Processing działa, gdy jest włączony i **co najmniej jedno zaznaczone wejście należy do grającego źródła**. Zmiana źródła, która włącza albo wyłącza processing, działa tak jak jego włączenie albo wyłączenie (rozdział 12, „Włączenie i wyłączenie processingu”): strumienie Icecast dostają je płynnie, a wyjście AES67 ma jedną krótką przerwę (około 40–90 ms, bez trzasku i bez powtórzonego dźwięku); Stereo Tool zostaje uruchomiony, póki zaznaczono którekolwiek wejście. Strumienie i wyjście AES67 dostają to samo: sygnał grającego źródła, w którym zaznaczone wejścia przeszły przez Stereo Tool (rozdział 11, „Które wejścia przetwarza processing”). Stacje z 1.5 i wcześniejszych mają zaznaczone wszystkie wejścia AES, gdy było włączone „wejścia AES67”, więc działają bez zmian.

## 8. Strumienie Icecast

![Strumienie: kodek, częstotliwość, bitrate z odpowiednikiem MP3, serwer, mountpoint, użytkownik, hasło](images/encoder/strumienie-bitrate.png)

Każdy strumień wysyła sygnał stacji do jednego mountpointu na serwerze Icecast.

| Pole | Opis |
|---|---|
| włączony | wyłączony strumień rozłącza się z serwerem |
| Kodek | MP3, AAC-LC, HE-AAC, HE-AACv2 albo FLAC (rozdział 9). Niedostępny kodek jest wyszarzony z opisem przyczyny |
| Częstotliwość | 48 / 44,1 / 32 / 24 / 22,05 kHz, zależnie od kodeka |
| Bitrate | lista zawiera tylko wartości dozwolone dla kodeka i częstotliwości. Przy AAC pod polem jest odpowiednik MP3 i podpowiedź profilu. FLAC nie ma bitrate'u |
| Gain strumienia | −60…+12 dB, co 0,5 dB, tylko dla tego strumienia. Sygnał powyżej 0 dBFS jest przycinany, nie zawija się |
| Serwer Icecast | nazwa serwera albo adres IPv4, bez `http://` i bez portu |
| Port | port serwera Icecast, zwykle 8000 |
| Mountpoint | zaczyna się od „/”, bez spacji, „?” i „#”, np. `/radio.mp3`. Ten sam serwer i mountpoint może mieć tylko jeden strumień, który nadaje: porównywane są tylko włączone strumienie włączonych stacji. Wyłączony strumień i wyłączona stacja (np. zapasowa) mogą mieć te same mountpointy |
| Użytkownik | zwykle `source` (puste pole oznacza `source`) |
| Hasło | hasło źródła Icecast. Wymagane dla włączonego strumienia |

**Hasła.** Panel nigdy nie pokazuje zapisanych haseł. Puste pole oznacza „bez zmian” (podpowiedź „zapisane (puste = bez zmian)”). Po zmianie serwera albo portu panel prosi: **„po zmianie serwera wpisz hasło ponownie”**. Bounce Encoder nie wyśle zapisanego hasła do innego serwera, więc bez nowego hasła strumienia nie da się zapisać.

**Zmiana strumienia w trakcie pracy** (np. bitrate'u): po zapisaniu ten strumień zamyka połączenie i łączy się od nowa, z nowymi ustawieniami. Inne strumienie i stacje nadają bez przerwy.

Każdy strumień ma własny wątek i dwie kolejki, więc wolny serwer albo sieć nie wstrzymuje innych strumieni ani stacji:
- **dźwięk przed kodekiem** (5 s): gdy kodek nie nadąża (przeciążony procesor), najstarsze ramki są odrzucane i liczone w Statystykach („Ramki: kolejka”);
- **dane do serwera** (5 s przy ustawionym bitrate, ale co najmniej 64 KB, więc przy niskich bitrate'ach dłużej: np. 64 KB to około 16 s przy 32 kb/s; FLAC: 5 s dźwięku przed kompresją): gdy serwer albo łącze nie nadąża, cała zaległa kolejka jest odrzucana (liczona w „Odrzucone”), a kodek zaczyna strumień od nowa od nowej ramki (FLAC: od nowego nagłówka). Słuchacze słyszą krótką przerwę, ale strumień zostaje poprawny i połączenie trwa.

## 9. Kodeki i bitrate

| Kodek | Biblioteka | Bitrate (kb/s) | Częstotliwości | Content-Type |
|---|---|---|---|---|
| MP3 | LAME, CBR, joint stereo | 32–320 przy 48 / 44,1 / 32 kHz (32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320); 32–160 przy 24 / 22,05 kHz (32 … 128, 144, 160) | 48 000, 44 100, 32 000, 24 000, 22 050 | `audio/mpeg` |
| AAC-LC | Fraunhofer FDK AAC, ADTS | 32–320 (przy 24 kHz najwyżej 288, przy 22,05 kHz najwyżej 264) | 48 000, 44 100, 32 000, 24 000, 22 050 | `audio/aac` |
| HE-AAC (v1) | FDK AAC, ADTS | 24–128 | 48 000, 44 100, 32 000 | `audio/aacp` |
| HE-AACv2 | FDK AAC, ADTS | 16–64 | 48 000, 44 100, 32 000 | `audio/aacp` |
| FLAC | libFLAC w kontenerze Ogg, poziom 5, 16 bit | bezstratny (zwykle 700–1000 kb/s przy 48 kHz, zależnie od materiału) | 48 000, 44 100, 32 000, 24 000, 22 050 | `audio/ogg` |

Wszystkie strumienie są stereo. Sygnał stacji ma 48 kHz; inne częstotliwości powstają przez resampling (libsamplerate). Panel odrzuca kombinacje, przy których kodek po cichu nadawałby z niższym bitrate'em niż ustawiony (np. MP3 192 kb/s przy 22,05 kHz).

### AAC a MP3
Przy tym samym brzmieniu AAC potrzebuje mniejszego bitrate'u niż MP3. Panel pokazuje odpowiednik pod polem Bitrate, a pełną tabelę pod przyciskiem *Tabela: AAC a MP3*:

| AAC | ≈ MP3 |
|---|---|
| HE-AACv2 32 kb/s | ~96 kb/s |
| HE-AAC 48–64 kb/s | ~128 kb/s |
| AAC-LC 96 kb/s | ~128–160 kb/s |
| AAC-LC 128 kb/s | ~192 kb/s |
| AAC-LC 192+ kb/s | ~256–320 kb/s |

**Który profil AAC:** HE-AACv2 do 48 kb/s, HE-AAC 48–96 kb/s, AAC-LC powyżej 96 kb/s. Gdy wybrany profil nie pasuje do bitrate'u, panel podpowiada lepszy (np. „przy 128 kb/s lepiej: AAC-LC”).

Wskazówki:
- Słuchacze w przeglądarkach i aplikacjach mobilnych: AAC-LC 128 kb/s albo HE-AAC 64 kb/s. Starsze odtwarzacze i urządzenia: MP3 128 kb/s.
- Słaby zasięg mobilny: HE-AACv2 32–48 kb/s.
- Przekaz do innego studia albo nadajnika, archiwum: FLAC. Ogg FLAC odtwarzają m.in. VLC i foobar2000; przeglądarki różnie, więc dla słuchaczy wybierz MP3 albo AAC. Bounce Encoder wysyła stronę Ogg co najmniej co ~250 ms dźwięku, więc Icecast nie rozłącza źródła nawet przy ciszy.
- Obciążenie procesora: HE-AAC to około 2–4% jednego rdzenia na strumień. 16 stacji × 8 strumieni to limit konfiguracji, a nie zalecenie: przy wielu strumieniach sprawdź obciążenie w Menedżerze zadań.

**Kodek niedostępny.** Bez pliku `libfdk-aac-2.dll` obok programu AAC, HE-AAC i HE-AACv2 są w panelu wyszarzone („kodek … niedostępny: brak biblioteki libfdk-aac obok programu”), a takie strumienie mają stan „kodek niedostępny”. MP3 (`libmp3lame.dll`) i FLAC działają dalej. Zainstaluj program ponownie, żeby przywrócić pliki.

## 10. Serwer Icecast i komunikaty błędów

### Ustawienia po stronie Icecasta (`icecast.xml`)
- **Hasło źródła**: `<authentication><source-password>` dla wszystkich mountpointów albo `<mount>` z własnym `<username>` i `<password>` dla jednego mountpointu. Te same dane wpisz w polach Użytkownik i Hasło.
- **Limit źródeł**: `<limits><sources>` musi być co najmniej równy liczbie strumieni wysyłanych na ten serwer (ze wszystkich enkoderów).
- **Source timeout**: `<limits><source-timeout>` (domyślnie 10 s) może zostać. Bounce Encoder wysyła dane bez przerwy, także przy ciszy.
- Bounce Encoder łączy się metodą `PUT` (Icecast 2.4 i nowsze), z `Expect: 100-continue`. Starszy serwer, który odrzuci `PUT`, dostaje automatycznie starsze żądanie `SOURCE`.
- Strumienie są wysyłane z `Ice-Public: 0`, więc nie trafiają do publicznych katalogów stacji. Nazwa strumienia (`Ice-Name`) to nazwa stacji.
- Połączenie z Icecastem jest zwykłym TCP (HTTP), bez TLS.

### Ponawianie połączenia
Po błędzie strumień próbuje ponownie po 1, 2, 5 i 10 s, potem co 10 s, bez końca. Stan w panelu to wtedy komunikat błędu, a licznik „Ponowienia” w Statystykach rośnie. Po każdym połączeniu kodek zaczyna od nowej ramki (FLAC: od nowego nagłówka strumienia), więc odtwarzacze dostają poprawny strumień.

### Komunikaty
| Stan strumienia | Znaczenie | Co sprawdzić |
|---|---|---|
| nadaje · N kb/s | strumień działa, N to rzeczywisty bitrate | — |
| łączenie… | trwa łączenie z serwerem | — |
| złe hasło lub użytkownik | Icecast odpowiedział 401 | hasło i użytkownik źródła w `icecast.xml` (także w sekcji `<mount>`), wielkość liter |
| mountpoint zajęty lub zabroniony | Icecast odpowiedział 403 | czy inny enkoder nie nadaje na ten mountpoint; limit `<sources>`; czy mountpoint jest dozwolony w konfiguracji serwera. Po zmianie strumienia Icecast bywa, że zwalnia mountpoint chwilę później: kolejna próba się uda |
| karta sieciowa Icecast niedostępna (adres …) | w Ustawieniach… wybrano kartę Icecast, której adresu nie ma teraz w komputerze | karta jest podłączona i ma ten adres; albo wybierz „automatycznie (system)” (rozdział 4); strumień łączy się sam, gdy karta wróci |
| serwer nieosiągalny | brak połączenia TCP w ciągu ~10 s | nazwa i port serwera, zapora (wychodzące połączenia), czy Icecast działa |
| nie można znaleźć serwera … | nazwa serwera nie istnieje w DNS | pisownia nazwy, DNS komputera; można wpisać adres IP |
| serwer nie odpowiada | połączenie jest, ale serwer nie odpowiedział w ciągu 5 s | czy pod tym portem działa Icecast, obciążenie serwera |
| nieprawidłowa odpowiedź serwera | odpowiedź nie wygląda jak Icecast | port (np. port HTTPS albo innej usługi), odwrotne proxy przed Icecastem |
| serwer zamknął połączenie | serwer rozłączył się przed odpowiedzią | logi Icecasta (`error.log`) |
| serwer odrzucił połączenie (HTTP N) | inny kod błędu HTTP | logi Icecasta |
| połączenie przerwane | połączenie zerwane w trakcie nadawania | sieć, restart Icecasta; strumień wraca sam |
| serwer nie odbiera danych | przez 10 s serwer nie przyjął żadnych danych | sieć, przeciążony serwer |
| kodek niedostępny | brak biblioteki kodeka | rozdział 9 |
| błąd kodera: … | kodek nie przyjął ustawień albo danych | logi; zgłoś błąd z treścią komunikatu |

## 11. Processing (Stereo Tool)

![Edycja stacji: sekcja Processing z przełącznikami wejść w wierszu Przetwarzaj, presetem, kluczem licencji, stanem i przyciskami Stereo Tool](images/encoder/processing.png)

Processing to Stereo Tool firmy Thimeo (wersja 11.08) wbudowany w Bounce Encoder: biblioteka `libStereoTool_64.dll` w folderze programu. Każda stacja może mieć własny Stereo Tool z własnym presetem. Stereo Tool przetwarza wybrane wejścia stacji (dowolną kombinację AES 1, AES 2, AES 3 i wejścia Icecast; niżej), zanim ich dźwięk trafi do strumieni, więc wszystkie strumienie stacji dostają ten sam dźwięk. Stacje bez processingu działają jak w wersji 1.0.

**Nigdy cisza z powodu processingu.** Gdy Stereo Tool się uruchamia, nie nadąża, zgłosi błąd, ulegnie awarii albo jego licencja nie obejmuje użytych funkcji, stacja płynnie (przenikanie 5 ms, bez trzasku) przechodzi na sygnał bez processingu: **wszystkie** wejścia grają wtedy bez przetwarzania, także te zaznaczone, a panel pokazuje przyczynę. Strumienie nadają dalej.

### Licencje (klucz na stację)
- **Jedna licencja Stereo Tool = jedna stacja z processingiem.** Klucz wpisz w edycji stacji (pole **Klucz licencji stacji**) albo raz jako **Domyślny klucz licencji Stereo Tool** w oknie Ustawienia… (rozdział 4): stacja bez własnego klucza używa domyślnego. Bez żadnego klucza processingu nie da się włączyć.
- Klucz wklejaj w całości, razem z nawiasami `<` i `>`.
- Klucz jest tajny jak hasła strumieni: panel nigdy go nie pokazuje (podpowiedź „zapisany (puste = bez zmian)”), nie ma go w logach ani w odpowiedziach usługi. Puste pole przy zapisie zostawia zapisany klucz, **Usuń klucz** go kasuje.
- Ten sam klucz na dwóch włączonych stacjach z processingiem (także klucz domyślny użyty przez dwie stacje): panel zapisuje zmiany, ale ostrzega „ten sam klucz licencji Stereo Tool co stacja …: sprawdź, czy licencja obejmuje obie stacje”.
- Licencja jest sprawdzana po pierwszych 0,5 s dźwięku i potem co 250 ms. Stereo Tool bez licencji na funkcję, której używa preset, może słyszalnie oznaczać dźwięk, dlatego taka stacja nadaje sygnał bez processingu, a panel wymienia funkcje bez licencji (stan „licencja: brak …”).

### Presety
Preset to plik `.sts` z ustawieniami Stereo Tool. Presety są wspólne dla wszystkich stacji i leżą w `C:\ProgramData\Bounce Encoder\stereotool\presets` (tylko dla administratorów).

- **Presety Stereo Tool…** (nad listą stacji) pokazuje listę z rozmiarem i stacjami, które używają presetu. **Wgraj preset…** dodaje plik `.sts` z dysku (do 4 MB, najwyżej 64 presety), **Pobierz** zapisuje preset na dysk, **Usuń** usuwa preset, którego nie używa żadna stacja.
- Nazwa presetu: litery, cyfry, spacja, „-”, „_” i „.”, z rozszerzeniem `.sts`, najwyżej 64 znaki. Polskie litery panel zamienia przy wgrywaniu na łacińskie (np. „Jazz łagodny.sts” → „Jazz lagodny.sts”). Wielkość liter nie ma znaczenia: `FM.sts` i `fm.sts` to ten sam preset.
- Preset może pochodzić z innego Stereo Tool (plik `.sts` zapisany w Stereo Tool na innym komputerze) albo z Bounce Encodera: przycisk **Zapisz jako preset…** zapisuje bieżące ustawienia stacji (niżej).

### Włączenie processingu na stacji
1. W **Edycja stacji** → sekcja **Processing** włącz przełącznik, zaznacz w wierszu **Przetwarzaj:**, które wejścia ma przetwarzać (**AES 1 · …**, **AES 2 · …**, **AES 3 · …**, **wejście Icecast**; patrz niżej), wybierz preset z listy (albo **Wgraj preset…**) i wpisz klucz licencji (albo zostaw puste pole, gdy jest klucz domyślny).
2. **Zapisz stację.** Strumienie stacji nadają dalej bez przerwy: najpierw bez processingu, a po około 1–2 s (uruchomienie Stereo Tool i sprawdzenie licencji) z processingiem, z płynnym przejściem.
3. Uruchomienie Stereo Tool trwa około 1 s na stację, a stacje uruchamiają go jedna po drugiej. Po starcie usługi z wieloma stacjami z processingiem ostatnia dostaje processing po kilkunastu sekundach (np. przy 16 stacjach po około 16 s); do tego czasu każda nadaje bez processingu.
4. Przy starcie processingu wysyłanie do strumieni zatrzymuje się jednorazowo na czas opóźnienia Stereo Tool (około 90 ms): nic nie jest wycinane ani wstawiane, dźwięk dociera do serwera o tyle później. Słuchacze tego nie słyszą (odtwarzacze mają własny bufor). Odtąd cała stacja ma to opóźnienie (pole **Opóźnienie**, zwykle około 90 ms).

Zmiana presetu w działającej stacji: płynne przejście na sygnał bez processingu, wczytanie presetu, sprawdzenie licencji i płynny powrót (około 1 s). Zmiana klucza albo portu interfejsu WWW uruchamia Stereo Tool stacji od nowa (kilka sekund bez processingu). Wyłączenie processingu: płynne przejście na sygnał bez processingu.

Gdy stacja ma preset, którego nie ma w folderze presetów (np. po ręcznej zmianie `config.json`), lista pokazuje go z dopiskiem „nie ma go w folderze presetów”, a stacja nadaje bez processingu. Processing ruszy sam po wgraniu presetu o tej nazwie.

### Które wejścia przetwarza processing
Stacja ma jeden Stereo Tool (jedna instancja i jedna licencja, tak jak w 1.5), a wiersz **Przetwarzaj:** w sekcji Processing mówi, **które wejścia** mają przez niego przechodzić. Ma jeden przełącznik na każde skonfigurowane wejście: **AES 1 · nazwa wejścia**, **AES 2 · …**, **AES 3 · …** oraz **wejście Icecast** (tylko gdy stacja ma włączone wejście Icecast albo wybór Icecasta jest już zapisany). Zaznaczyć można dowolną kombinację, np. tylko **AES 1** i **wejście Icecast**.
- Przełącznik wyłączonego wejścia jest przygaszony (dalej do kliknięcia; podpowiedź mówi „Wejście wyłączone — zapisane, ale nie gra”), a jego wybór jest zapisywany: zaznaczenie zostaje, gdy wejście włączysz z powrotem. Wyłączone wejście nic nie gra, więc nie liczy się do podpowiedzi poniżej ani do listy przetwarzanych wejść. Jeśli jedyne zaznaczone wejścia są wyłączone, Stereo Tool zostaje uruchomiony i czeka bez sygnału (stan „źródło bez processingu”), a po włączeniu takiego wejścia processing wchodzi po chwili: Stereo Tool, który jeszcze nie dostał sygnału, najpierw sprawdza licencję (około 0,5 s sygnał bez processingu), potem przenika do processingu. Włączenie i wyłączenie zaznaczonego wejścia nigdy nie uruchamia Stereo Tool od nowa (bez sprawdzania licencji). To samo dotyczy przełącznika **wejście Icecast**: gdy wejście Icecast jest wyłączone, wybór jest zapisany, ale nic nie jest wtedy przetwarzane.
- **Nowe wejście** jest zaznaczone, gdy zaznaczone są wszystkie pozostałe wejścia AES stacji (czyli „wszystkie” zostaje „wszystkimi”); w przeciwnym razie nie jest zaznaczone.
- Włączenie processingu, gdy nic nie zaznaczono, zaznacza wszystkie wejścia AES.
- Gdy zaznaczono część wejść AES, a część nie, panel pokazuje podpowiedź: „Wejścia bez processingu omijają Stereo Tool i grają z tym samym opóźnieniem; zwykle będą cichsze od przetworzonych — ustaw ich gain.”
- Gdy Stereo Tool działa, panel wymienia przetwarzane wejścia **po nazwach wejść**, takich jak w przełącznikach (część po „·”: w „AES 1 · Studio A” jest to „Studio A”; wejście bez żadnej nazwy występuje jako „AES 1”), a Icecast zawsze na końcu. Na liście stacji, w wierszu **Processing**, najpierw są CPU i opóźnienie, a lista na końcu („CPU 12 % · opóźnienie 90 ms · przetwarza: Studio A, Icecast”), więc w wąskiej kolumnie obcięta zostaje lista, a nie liczby (pełny tekst jest w podpowiedzi wiersza). Lista jest też w edycji stacji, w polu **Przetwarza** (między polami **Stan** i **Procesor**; „Studio A, Icecast”), i w **Statystykach** w kolumnie **Processing** tabeli stacji („przetwarza: Studio A, Icecast”). Gdy Stereo Tool nie działa, te miejsca pokazują stan („źródło bez processingu”, „nie nadąża” itd.) albo „—” przy stacji bez processingu.

**Wejścia grające jednocześnie** (np. muzyka i mikrofon). Stacja prowadzi wtedy dwie szyny: zaznaczone wejścia, które grają, są sumowane i idą do Stereo Tool, a pozostałe są sumowane osobno i omijają go. Szynę bez processingu stacja opóźnia dokładnie o opóźnienie Stereo Tool, więc po przetworzeniu obie szyny są sumowane z dokładnością do ramki i nie ma echa ani efektu filtra grzebieniowego. Na wyjściu stacji (strumienie Icecast i wyjście AES67) jest więc suma: przetworzone wejścia po Stereo Tool plus pozostałe bez zmian. Stereo Tool nie obejmuje wejść bez processingu: ich poziom nie jest ani wyrównywany, ani ograniczany limiterem, a zwykle będzie cichszy niż poziom przetworzonych wejść (kompresja i wzmocnienie z presetu). Ustaw więc **gain** takich wejść (rozdział 6) na słuch i tak, żeby suma z przetworzonymi wejściami mieściła się w poziomie, który przyjmuje nadajnik.

**Wejścia zastępujące się** (np. studio A, studio B i zapas; zwykle gra jedno). Zaznaczone wejście, które gra, przechodzi przez Stereo Tool. Niezaznaczone przechodzi obok, z tym samym opóźnieniem, więc przełączenie między nimi nie zmienia opóźnienia stacji i nie ma w nim przerwy. Zaznaczenie wejścia, które w danej chwili nie gra, niczego nie zmienia na antenie: Stereo Tool dostaje wtedy ciszę.

**Źródło bez zaznaczonego wejścia.** Stacja przetwarza grające źródło, gdy co najmniej jedno zaznaczone, **włączone** wejście należy do tego źródła: dla źródła AES67 jest to włączone wejście AES, dla Icecasta **wejście Icecast**. Gdy żadne nie należy (np. gra Icecast, a zaznaczono tylko wejścia AES, albo wyłączono lub odznaczono ostatnie zaznaczone wejście grającego źródła), stacja nadaje sygnał tego źródła bez processingu (stan „źródło bez processingu”). Co się dzieje ze Stereo Tool, zależy od tego, czy coś jeszcze jest zaznaczone:
- **Odznaczenie wejścia, gdy w grającym źródle zostaje inne zaznaczone wejście:** odznaczone wejście przechodzi na szynę bez processingu (płynnie, rampa 5 ms), bez przerwy. Źródło nadal jest przetwarzane.
- **Odznaczenie ostatniego zaznaczonego wejścia grającego źródła, gdy zaznaczone jest jeszcze inne wejście (np. wejście Icecast):** Stereo Tool zostaje uruchomiony i czeka bez sygnału (stan „źródło bez processingu”). Ponowne zaznaczenie wraca do processingu od razu (przenikanie 5 ms), bez ponownego uruchamiania Stereo Tool i bez sprawdzania licencji.
- **Odznaczenie wszystkiego (żadne wejście AES i nie wejście Icecast):** Stereo Tool się zatrzymuje (stan „nie wybrano źródła processingu”, panel ostrzega), a stacja nadaje bez processingu. Ponowne zaznaczenie wejścia **grającego źródła** uruchamia **nową instancję** Stereo Tool: sprawdzenie licencji, najpierw sygnał bez processingu, po około 1–2 s processing. Wyjście AES67 ma wtedy krótką przerwę (około 90 ms), tak jak przy włączeniu processingu na stacji (patrz wyżej). Zaznaczenie wejścia, które do grającego źródła nie należy (np. tylko **wejście Icecast**, gdy gra AES67), też uruchamia Stereo Tool, ale ten czeka bez sygnału (stan „źródło bez processingu”) — bez przerwy na wyjściu AES67.
- **Wyłączenie albo włączenie zaznaczonego wejścia** nigdy nie uruchamia Stereo Tool od nowa: gdy zostaje inne zaznaczone, włączone wejście, nic się nie zmienia w processingu; gdy nie zostaje, Stereo Tool czeka jak w drugim punkcie.

Strumienie Icecast przechodzą przy zmianach drogi processingu płynnie (przenikanie 5 ms), a **wyjście AES67 ma przy każdej takiej zmianie, która włącza albo wyłącza processing źródła, jedną krótką przerwę** (około 40–90 ms, bez trzasku i bez powtórzonego dźwięku, niepoliczoną jako luka), bo ma stałe opóźnienie, które zmienia się razem z processingiem (rozdział 12). Odbiornik AES67 słyszy więc przerwę przy przełączeniu awaryjnym, które zmienia processing.

**Zmiana zaznaczenia na antenie.** Zapis stacji, który przenosi wejście między processingiem a obejściem, jest płynny: wejście wygasza się w jednej szynie i wchodzi w drugiej w tych samych ramkach (rampa 5 ms), bez trzasku, bez powtórzonego i bez pominiętego dźwięku. Stereo Tool i strumienie nie są przy tym uruchamiane od nowa. Wyjątkiem jest zmiana, która włącza albo wyłącza processing źródła (wyżej): ma przerwę wyjścia AES67 jak każde włączenie i wyłączenie processingu.

**Obejście Stereo Tool.** Gdy Stereo Tool jest w obejściu (uruchamianie, błąd, „nie nadąża”, licencja, zapis presetu, zmiana presetu), **wszystkie wejścia** grają bez processingu: zaznaczone i niezaznaczone dochodzą do wyjścia jako suma, na tym samym opóźnieniu, bez ciszy i bez skoków poziomu. Przejście z i do processingu dotyczy tylko zaznaczonych wejść (przenikanie 5 ms); niezaznaczone grają dalej bez zmian.

**Stacje z wcześniejszych wersji.** Plik konfiguracji z 1.5 albo starszy nie ma wyboru przy wejściach: stacja dostaje go z dawnego przełącznika „wejścia AES67”. Gdy był włączony, **wszystkie wejścia AES są zaznaczone** i stacja działa tak samo jak w 1.5; wejście Icecast zostaje, jak było. Stacja ze wszystkimi wejściami zaznaczonymi nie ma szyny bez processingu.

**Powrót do 1.5.** Wersja 1.6 nadal zapisuje dawny przełącznik „wejścia AES67” w pliku, jako „zaznaczono którekolwiek wejście AES”. Bounce Encoder 1.5, który wczyta taki plik, **przetwarza wszystkie wejścia AES, gdy zaznaczone jest którekolwiek** (nie zna wyboru pojedynczych wejść). Przed powrotem do 1.5 pamiętaj, że stacja z częścią zaznaczonych wejść zacznie przetwarzać wszystkie.

### Strojenie: interfejs WWW Stereo Tool
Każda stacja z processingiem ma interfejs WWW swojego Stereo Tool (pełne ustawienia, mierniki), pod adresem `http://127.0.0.1:<port>/`, gdzie port to port bazowy (domyślnie 8100) + numer stacji (0–15). Numer stacja dostaje przy dodaniu i zachowuje go na stałe, także gdy inne stacje są usuwane albo przestawiane (pole **Interfejs WWW** pokazuje adres, gdy processing działa).

- **Otwórz Stereo Tool** otwiera ten interfejs w nowej karcie, ale **tylko w panelu otwartym na komputerze z Bounce Encoderem** (pod `http://127.0.0.1:8070`). Interfejs nasłuchuje wyłącznie na `127.0.0.1`, więc z innego komputera jest nieosiągalny (celowo). Z innego komputera połącz się z komputerem enkodera przez **pulpit zdalny** i tam otwórz panel. W panelu otwartym zdalnie przycisk jest wyłączony z tym wyjaśnieniem.
- **Hasło interfejsu WWW.** Adres `127.0.0.1` otworzy każdy, kto pracuje na komputerze enkodera (także inny użytkownik albo program na tym komputerze), dlatego interfejs WWW Stereo Tool pyta o własne hasło Stereo Tool (konto Admin). Bounce Encoder ustawia je sam: losowe, osobne dla każdej stacji. Pokazuje je przycisk **Pokaż hasło** obok „Otwórz Stereo Tool”, tylko po zalogowaniu do panelu, z przyciskiem **Kopiuj** (gdy przeglądarka nie pozwala kopiować, hasło jest zaznaczone: Ctrl+C). Hasła nie ma w logach, w stanie usługi ani w zapisanych presetach. Zostaje to samo przy zmianie presetu i przy **Uruchom ponownie processing**; nowe dostaje nowy Stereo Tool stacji (zmiana klucza albo portu, ponowne uruchomienie usługi). Hasło ustawione w interfejsie WWW zostanie nadpisane przy najbliższym wczytaniu presetu.
- Zmiany w interfejsie WWW działają od razu, ale **nie są zapisywane w presecie**. Przepadają przy ponownym uruchomieniu usługi, zmianie presetu albo klucza. Żeby je zachować, kliknij **Zapisz jako preset…**, podaj nową nazwę (np. „Radio X strojony.sts”), a potem wybierz ten preset w stacji i zapisz stację. Zapis trwa zwykle ułamek sekundy (najwyżej 10 s); jeśli trwa dłużej niż 0,2 s, stacja na ten czas nadaje bez processingu.
- **Uruchom ponownie processing** wychodzi z obejścia (np. po poprawieniu ustawień, które nie mieściły się w licencji) i próbuje od nowa. Działający Stereo Tool zostaje z bieżącymi ustawieniami (także z interfejsu WWW); po błędzie powstaje nowy.
- Presety wybieraj **w panelu**, nie w menu presetów interfejsu WWW Stereo Tool: tylko preset wczytany przez Bounce Encoder przechodzi przez wyłączenie funkcji sieciowych (niżej).

### Funkcje sieciowe Stereo Tool
Stereo Tool ma własne funkcje sieciowe: wyjście strumieniowe (Icecast/Shoutcast), serwer UECP (RDS), nadawanie i odbiór MicroMPX, Kantar, przekaźnik RDS, RDS przez sieć LAN, wejście Livewire, wykrywanie Livewire/Dante/Ravenna (AES67), a także dwa sposoby samodzielnego wczytywania ustawień (Poll STS i harmonogram presetów). Preset zapisany w Stereo Tool na innym komputerze może mieć którąś z nich włączoną, np. wysyłać strumień do produkcyjnego Icecasta jako drugie źródło albo nasłuchiwać na porcie UECP. Dlatego Bounce Encoder **wyłącza je wszystkie** zaraz po uruchomieniu Stereo Tool stacji i **po każdym wczytaniu presetu**, i sprawdza, że są wyłączone. Działa tylko interfejs WWW tej stacji (na `127.0.0.1`, z hasłem). Jeśli Stereo Tool którejś nie wyłączy, stacja nadaje bez processingu, a stan mówi „Stereo Tool nie wyłączył funkcji sieciowej: …”. Nie włączaj tych funkcji w interfejsie WWW: działałyby do najbliższego wczytania presetu.

### Po awarii usługi
Żeby awaria wewnątrz Stereo Tool nie powtarzała się w kółko (usługa po awarii uruchamia się ponownie po 5 s), Bounce Encoder zapisuje przy starcie znacznik `C:\ProgramData\Bounce Encoder\running.marker`, który usuwa już początek zatrzymania usługi, więc zatrzymanie przerwane przez Windows przy restarcie (np. po aktualizacji) nie wyłącza processingu przy następnym starcie. Jeśli usługa przy starcie znajdzie znacznik z poprzedniego uruchomienia (awaria, zabicie procesu, wyłączenie zasilania), a wtedy działał processing, **każda stacja z processingiem startuje bez niego**: nadaje sygnał bez processingu, stan „wyłączony po awarii usługi · uruchom ponownie processing” (pełna przyczyna: „awaria przy poprzednim uruchomieniu — processing wyłączony, uruchom ponownie ręcznie”), a log ma ostrzeżenie z nazwami stacji. Processing stacji wraca po **Uruchom ponownie processing**, po zapisaniu tej stacji w panelu albo po zmianie jej ustawień processingu (preset, klucz). Przed ponownym włączeniem sprawdź log z poprzedniego uruchomienia; jeśli awaria wraca przy tym samym presecie, zgłoś go z logiem.

### Instalator bez Stereo Tool
Repozytorium Bounce Encodera i pliki budowane na GitHubie (artefakty `BounceEncoder-setup` i `BounceEncoder-binaries`) są publiczne, więc nie zawierają niczego od Thimeo: ani `libStereoTool_64.dll`, ani noty `StereoTool-NOTICE.txt`. Z takim instalatorem processing pokazuje „brak biblioteki Stereo Tool …”, a reszta programu działa normalnie (stacje bez processingu). Instalacja takiego instalatora na miejscu wcześniejszej pełnej zostawia bibliotekę i notę na miejscu. Pełny instalator buduje się lokalnie z tych samych plików i biblioteki z SDK Thimeo (rozdział 19, „Budowanie ze źródeł”); tylko ten trafia do stacji.

### Stan processingu
Stan widać w edycji stacji (pola **Stan**, **Procesor**, **Opóźnienie**, **Interfejs WWW**) i w skrócie na liście stacji. Pełna przyczyna jest w podpowiedzi i w logu. Od 1.6 lista stacji, edycja stacji i kolumna **Processing** w Statystykach wymieniają, co jest przetwarzane (np. „przetwarza: Studio A, Icecast”; rozdział 11, „Które wejścia przetwarza processing”).

| Stan | Znaczenie | Co zrobić |
|---|---|---|
| działa · CPU N % | Stereo Tool przetwarza zaznaczone wejścia stacji. CPU to czas pracy Stereo Tool w stosunku do czasu dźwięku (100 % = jeden rdzeń) | — |
| działa · CPU N % (ponad 80 %) | Stereo Tool zajmuje ponad 80 % czasu jednego rdzenia (kolor ostrzeżenia na liście i w edycji stacji): przy chwilowym obciążeniu komputera może zacząć nie nadążać | lżejszy preset, mniej stacji z processingiem na tym komputerze albo szybszy procesor (niżej) |
| źródło bez processingu | processing jest włączony, ale żadne zaznaczone, włączone wejście nie należy do grającego źródła stacji (Stereo Tool czeka bez sygnału); stacja nadaje sygnał tego źródła bez processingu | zaznacz wejście tego źródła w wierszu **Przetwarzaj:**, jeśli ma być przetwarzane; w przeciwnym razie nic |
| nie wybrano źródła processingu | processing jest skonfigurowany, ale w wierszu **Przetwarzaj:** nie zaznaczono żadnego wejścia; stacja nadaje bez processingu | zaznacz co najmniej jedno wejście |
| uruchamianie… | Stereo Tool się uruchamia (około 1 s; po starcie usługi stacje po kolei, więc ostatnia może czekać kilkanaście sekund), stacja nadaje bez processingu | — |
| sprawdzanie licencji… | pierwsze 0,5 s dźwięku przez Stereo Tool, na antenie jeszcze bez processingu | — |
| zapis presetu… | trwa **Zapisz jako preset…** | — |
| nie nadąża · ponowna próba za … | Stereo Tool zalega ponad 200 ms (przeciążony procesor albo zbyt ciężki preset); stacja nadaje bez processingu | Bounce Encoder sam próbuje ponownie po 30 s, potem po 2, 5 i dalej co 10 min; po 10 min pracy bez problemu licznik prób zaczyna się od nowa. Sprawdź obciążenie procesora (niżej) |
| licencja: brak … | licencja nie obejmuje wymienionych funkcji presetu; stacja nadaje bez processingu (bez automatycznych prób) | wyłącz te funkcje w interfejsie WWW, zapisz preset i **Uruchom ponownie processing**, albo użyj klucza z odpowiednią licencją |
| błąd Stereo Tool | Stereo Tool zgłosił błąd przy przetwarzaniu | **Uruchom ponownie processing**; gdy wraca, inny preset; log |
| czeka na Stereo Tool… | Stereo Tool nie wrócił z wywołania; ponowne uruchomienie czeka na niego | poczekaj; jeśli trwa, uruchom ponownie usługę |
| wyłączony po awarii usługi · uruchom ponownie processing | poprzednie uruchomienie usługi skończyło się awarią (albo zabiciem procesu), gdy działał processing; stacja nadaje bez processingu (niżej, „Po awarii usługi”) | sprawdź log z poprzedniego uruchomienia; **Uruchom ponownie processing** albo zapisz stację |
| Stereo Tool nie wyłączył funkcji sieciowej: … | preset włącza funkcję sieciową Stereo Tool, której Stereo Tool nie dał wyłączyć; stacja nadaje bez processingu (niżej, „Funkcje sieciowe Stereo Tool”) | wyłącz tę funkcję w presecie (w Stereo Tool, na którym go zrobiono), wgraj go ponownie |
| awaria: uruchom ponownie usługę | Stereo Tool uległ awarii. Jego pamięć zostaje zajęta, a do ponownego uruchomienia usługi nie powstanie żaden nowy Stereo Tool (inne stacje działają dalej) | `services.msc` → Bounce Encoder → Uruchom ponownie (w oknie serwisowym); log; zgłoś preset, przy którym to się stało |
| brak biblioteki Stereo Tool … / nieobsługiwana wersja … | brak `libStereoTool_64.dll` w folderze programu (np. instalator z GitHuba, bez Stereo Tool) albo inna wersja niż 11.08 | zainstaluj pełny instalator (z biblioteką; niżej, „Instalator bez Stereo Tool”) |
| inny komunikat (np. „Stereo Tool nie wczytał presetu …”) | Stereo Tool nie mógł się uruchomić z tymi ustawieniami | sprawdź preset (wgraj ponownie), log |

Nagłówek sekcji Processing pokazuje wersję biblioteki („Stereo Tool 11.08”) albo przyczynę, dla której jest niedostępna.

### Procesor i pamięć
Stereo Tool jest ciężki: każda stacja z processingiem to osobna instancja Stereo Tool, która zajmuje **około 600 MB pamięci** i **jeden rdzeń procesora**. Do tego jeden rdzeń na odbiór AES67, kodeki i wysyłanie. Utrzymuj obciążenie całego procesora (Menedżer zadań) **najwyżej na 50 %**, żeby chwilowe skoki (inne programy, aktualizacje Windows) nie spowodowały stanu „nie nadąża”. Stacja, której Stereo Tool zajmuje ponad 80 % czasu rdzenia, jest w panelu oznaczona kolorem ostrzeżenia („CPU N % (ponad 80 %)”).

Szacunek (1 rdzeń i około 600 MB na instancję Stereo Tool, 1 rdzeń na wejścia i wyjścia, procesor obciążony najwyżej w połowie):

| Stacje z processingiem | Procesor | Pamięć RAM |
|---|---|---|
| 4 | około 10–12 rdzeni | 16 GB |
| 8 | około 18–20 rdzeni | 32 GB |
| 16 | około 34–36 rdzeni | 32–64 GB, albo dwa komputery po 8 stacji |

Jedna instancja Stereo Tool pracuje na jednym rdzeniu, więc **szybkość pojedynczego rdzenia jest ważniejsza niż liczba rdzeni**: lepiej sprawdzają się procesory z wysokim taktowaniem (np. stacjonarne). To szacunek: zużycie zależy od presetu. Przed pracą na antenie zmierz obciążenie na docelowym komputerze z docelowymi presetami i liczbą stacji (panel pokazuje CPU każdej stacji, TESTY.md) i plan zasilania ustaw na „Wysoka wydajność” (rozdział 15).

### Identyfikatory stacji i porty
- Nowa stacja zawsze dostaje nowy identyfikator (`s1`, `s2`, …), nigdy identyfikator usuniętej stacji, więc nie przejmie jej plików Stereo Tool (`stereotool\station-<id>\`, usuwane razem ze stacją).
- Porty interfejsów WWW: port bazowy + numer stacji (0–15), domyślnie 8100–8115. Nie mogą obejmować portu panelu. Reguła zapory TCP instalatora („Bounce Encoder (panel TCP)”) dotyczy całego programu `BounceEncoder.exe`, więc nie ogranicza tych portów; interfejsy są osiągalne tylko z tego komputera, bo nasłuchują wyłącznie na `127.0.0.1`, i pytają o hasło (wyżej). Innych portów Stereo Tool nie otwiera (funkcje sieciowe są wyłączone, wyżej).

## 12. Wyjście AES67

![Edycja stacji: sekcja Wyjście AES67 z nazwą, adresem multicast, czasem pakietu, stanem i przyciskami SDP](images/encoder/aes67-edycja.png)

Stacja może oprócz strumieni Icecast nadawać swój gotowy sygnał jako strumień **AES67** do sieci AoIP, np. do nadajnika FM albo kodeka linku. Wyjście jest opcjonalne i domyślnie wyłączone (także po aktualizacji z 1.1). Stacje bez wyjścia AES67 działają jak w 1.1.

### Co wyjście nadaje
- **Ten sam sygnał co strumienie Icecast.** Bez processingu stacji to sygnał grającego źródła: miks wejść AES67 (wejścia po gainie i opóźnieniu) albo wejście Icecast (rozdział 7); przy 0 dB tor wejście → wyjście jest bit w bit. **Stacja z włączonym processingiem Stereo Tool wysyła wejścia wybrane do processingu po Stereo Tool, a pozostałe obok niego, z tym samym opóźnieniem (rozdział 11); stacja bez processingu nie przechodzi przez Stereo Tool wcale.** Wyjście niczego w Stereo Tool nie zmienia i go nie wymaga.
- Format jest stały: L24, 48 kHz, 2 kanały (stereo), payload type 98, UDP 5004. Bez resamplingu i kodeka. Gdy stacja nadaje sygnał bez processingu, bo Stereo Tool nie działa (rozdział 11), wyjście też niesie sygnał bez processingu: nigdy ciszę z tego powodu.
- Wyjście nie ma własnego gainu. Poziom ustawia się w Stereo Tool albo w odbiorniku.
- Jedno wyjście na stację. Kilka urządzeń może odbierać ten sam multicast.

### Ustawienia (Edycja stacji → Wyjście AES67)
| Pole | Znaczenie |
|---|---|
| przełącznik **Nadawanie do sieci** | włącza wyjście stacji; zacznie nadawać po zapisaniu stacji |
| **Nazwa** | nazwa strumienia w ogłoszeniu SAP i w SDP; pusta: nazwa stacji |
| **Adres multicast** | adres IPv4 z zakresu `239.x.x.x`, unikalny wśród stacji; pusty: adres domyślny |
| **Czas pakietu** | 1 ms (standard), 1,333 ms albo 4 ms (mniejsze obciążenie sieci i procesora); odbiornik musi obsługiwać wybrany czas |

**Adres domyślny** to `239.69.110.N`, gdzie N = stały numer stacji + 1 (ten sam numer, od którego liczy się port interfejsu WWW Stereo Tool, rozdział 11): stacja o numerze 0 dostaje `239.69.110.1`, o numerze 15 `239.69.110.16`. Adres zależy od numeru stacji, a nie od jej miejsca na liście, więc nie zmienia się po przestawieniu ani usunięciu innych stacji. BounceAES Master używa adresów `239.69.100.x`, więc oba programy na jednym komputerze się nie zderzają. Pole stanu pokazuje adres, na którym wyjście faktycznie nadaje.

Panel odrzuca przy zapisie: adres spoza `239.x.x.x`, ten sam adres wyjścia na dwóch stacjach, czas pakietu spoza listy oraz **pętlę**: wejście stacji, którego SDP ma adres multicast równy adresowi wyjścia którejkolwiek stacji tego enkodera („to wyjście AES67 tego enkodera (…): pętla”).

![Lista stacji: znaczek AES67 z kropką stanu przy stacji z włączonym wyjściem](images/encoder/aes67-stacje.png)

Na liście stacji stacja z włączonym wyjściem ma znaczek **AES67** z kropką: zielona (nadaje), żółta (czeka na zegar PTP, zegar podtrzymany albo konflikt adresu), czerwona (błąd).

### Ogłaszanie SAP i SDP
- Enkoder ogłasza włączone wyjścia przez **SAP** (grupa `239.255.255.255`, port 9875) co 30 s, więc urządzenia i programy, które słuchają SAP, widzą strumień same. Ogłoszenie jest wycofywane po wyłączeniu wyjścia i przy zatrzymaniu usługi.
- Ogłoszenia nie ma, dopóki wyjście czeka na pierwszy zegar PTP albo ma błąd.
- Dla odbiorników, które SAP nie obsługują (większość nadajników i kodeków linku), użyj przycisków **Kopiuj SDP** (do schowka; gdy przeglądarka nie pozwala, SDP jest zaznaczone: Ctrl+C) i **Pobierz SDP** (plik `<nazwa stacji>.sdp`) i wczytaj SDP w odbiorniku. Przyciski działają, gdy wyjście jest włączone i zapisane. Ten sam plik daje `GET /api/stations/<id>/aes67.sdp` (po zalogowaniu). SDP zawiera tylko parametry strumienia (adres, port, format, zegar PTP), żadnych kluczy ani haseł.
- **BounceAES Master** na tym samym komputerze albo w sieci: **Dodaj źródło…** otwiera okno „Dodaj źródło”, które pokazuje ogłoszenia SAP; przycisk **Dodaj** przy strumieniu stacji tworzy subskrypcję (albo **Wklej SDP…**). **Axia** i **Orban**: dodaj strumień z SDP (albo z ogłoszenia SAP, jeśli urządzenie je pokazuje) i ustaw u odbiorcy opóźnienie linku (niżej).

### Opóźnienie wyjścia i opóźnienie linku odbiornika
Wyjście niesie dźwięk ze stałym opóźnieniem względem miksu stacji: opóźnienie odbioru stacji + 10 ms (takt stacji) + 10 ms zapasu; stacja z processingiem dostaje dodatkowo opóźnienie Stereo Tool (około 90 ms) i jeszcze 10 ms zapasu na pracę wątku processingu (razem 20 ms zapasu). Dochodzi do tego opóźnienie wejścia stacji (pole **Opóźnienie**). Pole **Opóźnienie wyjścia** pokazuje całość w ms, np. około 25 ms bez processingu przy opóźnieniu odbioru 5 ms (5 + 10 + 10) i około 125 ms z processingiem (5 + 10 + 90 + 10 + 10). Wartość jest stała, dopóki nie zmienisz opóźnienia odbioru albo nie włączysz lub wyłączysz processingu.

**Zalecane opóźnienie linku odbiornika (link offset): co najmniej 3 × czas pakietu**, czyli 3 ms przy 1 ms, 4 ms przy 1,333 ms i 12 ms przy 4 ms. Enkoder pracuje w Windows, a jego wątek wysyłający ma jitter większy niż sprzęt AoIP; zbyt małe opóźnienie linku w odbiorniku daje trzaski albo „spóźnione pakiety” po stronie odbiornika.

### Zegar PTP
- Wyjście używa tego samego zegara co wejścia. W roli **tylko slave** (domyślnej) enkoder podąża za zegarem z sieci i nie nadaje go; w rolach „automatyczna” i „preferowany master” może zostać masterem (rozdziały 4 i 15). Gdy komputer jest masterem, zegar liczy się jako zsynchronizowany i wyjście nadaje.
- **Zanim zegar PTP zsynchronizuje się po raz pierwszy od startu usługi, wyjście nie nadaje i nie ogłasza się** (stan „czeka na zegar PTP”). Zwykle trwa to kilka sekund po starcie.
- **Po pierwszej synchronizacji wyjście nadaje dalej, także gdy master zniknie** (np. Orban wyłączony albo przerwa w sieci): zegar jest podtrzymywany na ostatniej częstotliwości, stan to „zegar podtrzymany (brak mastera PTP)” w kolorze ostrzeżenia, a log ma wpis. Odbiornik zsynchronizowany z innym zegarem może po dłuższym czasie odpłynąć. Po powrocie mastera wyjście wraca na jego zegar (z jednym krótkim ponownym ustawieniem, niżej).
- **PTP wyłączony** w Ustawieniach…: wyjście nie nadaje (stan „PTP wyłączony — wyjście AES67 wymaga zegara PTP”).

### Włączenie i wyłączenie processingu, restart Stereo Tool
Wyjście ma stałe opóźnienie, więc zmiana opóźnienia ustawia je na nowo: dźwięk ściszany jest w 5 ms, potem cisza, a potem narasta w 5 ms. Żaden dźwięk nie jest powtarzany, a taka przerwa nie jest liczona jako luka. Odbiornik słyszy jedną krótką przerwę, podobnie jak strumienie Icecast.
- **Włączenie processingu**: przerwa mniej więcej tak długa jak opóźnienie Stereo Tool (około 90 ms; plus zapas, który processing dokłada).
- **Wyłączenie processingu**: krótkie ciche przekazanie wyjścia stacji (około 15–20 ms), a z sygnału znika mniej więcej tyle programu, ile wynosiło opóźnienie Stereo Tool (około 90 ms jest pominięte, nie powtórzone).
- **Ponowne uruchomienie Stereo Tool** zwykle nie wymaga ponownego ustawienia (opóźnienie Stereo Tool się nie zmienia); jeśli się zmieni, przerwa jest taka jak przy włączeniu.
- **Skok zegara PTP** tylko wyłania dźwięk od nowa (narastanie 5 ms), bez przerwy o długości opóźnienia.
- Zmiana opóźnienia odbioru stacji działa tak samo jak włączenie processingu.
- **Zmiana źródła stacji**, która włącza albo wyłącza processing (np. przełączanie awaryjne na źródło, do którego nie należy żadne zaznaczone wejście z wiersza **Przetwarzaj:**, rozdział 11), działa na wyjściu AES67 jak włączenie albo wyłączenie processingu: jedna krótka przerwa (około 40–90 ms, bez trzasku). Zmiana źródła bez zmiany processingu jest bez przerwy, tak samo jak przeniesienie wejścia między processingiem a obejściem (rozdział 11).

### Konflikt adresu
Enkoder słucha ogłoszeń SAP na karcie AoIP (na Windows gniazdo SAP jest związane z adresem tej karty, rozdział 15). Gdy **inne urządzenie ogłasza ten sam adres multicast** co włączone wyjście (także BounceAES Master na tym samym komputerze), stan wyjścia dostaje ostrzeżenie „Ten sam adres ogłasza …” (nazwa i adres nadawcy), kropka robi się żółta, a log ma wpis. To tylko ostrzeżenie: wyjście nadaje dalej, a **adresu nigdy nie zmienia samo**, bo nadajnik jest zapisany na ten adres. Zmianę (adresu tego wyjścia albo drugiego urządzenia) robi obsługa. Ostrzeżenie znika od razu, gdy drugie urządzenie wycofa swoje ogłoszenie (np. zostanie wyłączone w sposób zwykły), a w przeciwnym razie najpóźniej około 5 minut po jego ostatnim ogłoszeniu (ogłoszenie bez odświeżenia wygasa po 5 minutach, sprawdzane co 10 s). Po zmianie adresu własnego wyjścia ostrzeżenie przelicza się przy najbliższym sprawdzeniu (do 10 s). Konflikt wykrywa się tylko wtedy, gdy wyjście jest ogłaszane, czyli nie w stanie „czeka na zegar PTP” ani w stanie błędu.

### Karta sieciowa i zapora
Wyjście nadaje przez kartę AoIP wybraną w Ustawieniach…. **Przy włączonym wyjściu ustaw kartę jawnie** (nie „Automatycznie”): wyjście nie powinno zmieniać karty samo. Jedno wyjście wysyła około **1,2 Mbit/s** na stację (L24 stereo, 48 kHz). Gdy karta przy starcie usługi jest rozłączona, usługa ponawia próbę sama (tak jak dla wejść) i do tego czasu wyjście ma stan błędu. Instalator dodaje dwie reguły zapory dla programu `BounceEncoder.exe` (UDP i TCP dla panelu, rozdział 2); wyjście potrzebuje tylko **ruchu wychodzącego multicast**: UDP 5004 na adres grupy i SAP (UDP 9875 na `239.255.255.255`). Nie otwiera żadnych nowych portów przychodzących. Odbiornik AES67 w innej podsieci niż karta AoIP odbierze multicast tylko wtedy, gdy router go przekazuje (to nie dotyczy zapory komputera enkodera). Przełącznik musi przenosić multicast (IGMP snooping z querierem: odbiorniki dołączają do grupy same).

### Statystyki
**Statystyki → Wyjście AES67** pokazują dla każdej stacji z wyjściem: stan, adres (`adres:5004`), **Pakiety**, **Luki** i **Błędy wysyłania**. W edycji stacji ta sama para jako „Pakiety · Luki”.
- **Luki** to pakiety, które wyszły z ciszą, bo dźwięku stacji zabrakło na czas (komputer nie nadążył albo stacja stała). **Powinny zostać na 0** (jak „Pominięte ramki” stacji). Ponowne ustawienie po zmianie processingu (wyżej) luką nie jest.
- **Błędy wysyłania** to pakiety, których gniazdo nie przyjęło (karta rozłączona, brak trasy) oraz pakiety pominięte po zatrzymaniu wątku wysyłającego albo przerwie w pracy karty. Powinny zostać na 0.

### Rozwiązywanie problemów
| Objaw | Sprawdź |
|---|---|
| „czeka na zegar PTP”, brak pakietów | PTP musi zsynchronizować się choć raz od startu usługi (albo komputer musi zostać masterem): pasek stanu „PTP: zsynchronizowany”, domena PTP i karta AoIP (rozdział 15), master w sieci (Orban), zapora UDP 319/320 |
| „PTP wyłączony — wyjście AES67 wymaga zegara PTP” | włącz PTP w Ustawieniach… |
| „błąd: nie można nadawać multicastu przez kartę …” albo „nie można otworzyć gniazda nadawczego AES67” | karta AoIP w Ustawieniach… (rozłączona, zły adres); usługa ponawia sama; adres karty w Statystykach (Usługa → Karta sieciowa) |
| Enkoder nadaje (rosną pakiety), odbiornik cichy | adres i port w SDP odbiornika (Kopiuj SDP / Pobierz SDP, albo **Dodaj źródło…** w BounceAES Master przez SAP); czas pakietu obsługiwany przez odbiornik (spróbuj 1 ms); IGMP snooping z querierem na przełączniku (multicast dociera tylko do portów, które go zażądały); zapora odbiornika; odbiornik na tej samej podsieci i karcie |
| Odbiornik trzeszczy albo zgłasza spóźnione pakiety | opóźnienie linku odbiornika: co najmniej 3 × czas pakietu (wyżej); zegar PTP odbiornika w tej samej domenie; po utracie mastera zegar podtrzymany dryfuje względem odbiornika |
| Rosną **Luki** | komputer nie nadąża: obciążenie procesora (najwyżej 50 %), plan zasilania „Wysoka wydajność”, ustawienia karty sieciowej (rozdział 15), liczba stacji z processingiem (rozdział 11); sprawdź też, czy stacja nie została zatrzymana |
| „Ten sam adres ogłasza …” | inne urządzenie (albo BounceAES Master) nadaje na tym samym adresie: zmień adres jednego z nich; enkoder sam adresu nie zmienia |
| „zegar podtrzymany (brak mastera PTP)” | master PTP zniknął: sprawdź Orbana i sieć; wyjście nadaje dalej, wraca na zegar mastera samo |
| Przy włączeniu processingu krótka przerwa na wyjściu | zamierzone: ponowne ustawienie (wyżej) |
| Zapis stacji odrzucony: „pętla” albo „ten sam adres wyjścia AES67 co …” | wejście stacji odbiera wyjście tego enkodera: usuń je; dwie stacje na jednym adresie: zmień jeden adres |
| Brak ogłoszenia SAP w odbiorniku, choć wyjście nadaje | SAP bywa niewidoczny przez przełącznik albo odbiornik go nie obsługuje: użyj SDP z przycisków; SAP idzie co 30 s |

## 13. Ekran mierników

Od wersji 1.3 panel ma **ekran mierników**: pionowe mierniki stereo (L i P) wybranych sygnałów, z nazwą pod spodem, na całą wysokość ekranu, jak mierniki konsoli. Ekran nadaje się na monitor w studiu albo w reżyserce. Pokazuje się **bez logowania**. Jest domyślnie wyłączony: dopóki nie wybierzesz żadnego miernika, panel zachowuje się jak w 1.2.

### Które mierniki pokazać
Wybór jest w edycji stacji (rozdział 5):
- **Na ekranie mierników**: przełącznik przy każdym wejściu. Miernik pokazuje wejście przed jego gainem, czyli sygnał tak, jak przyszedł. Podpisem jest nazwa wejścia.
- **Na ekranie mierników** przy wejściu Icecast (rozdział 7): miernik wejścia Icecast przed jego gainem, z podpisem „Icecast”.
- **Wyjście stacji na ekranie mierników**: przełącznik w sekcji stacji. Miernik pokazuje sygnał grającego źródła, ten sam, który dostają strumienie Icecast i wyjście AES67 (rozdział 12), przed gainem strumienia. Gdy stacja ma processing i działa, jest to sygnał po Stereo Tool, razem z wejściami, które go omijają (rozdział 11). Podpisem jest „wyjście”.

Zapis stacji działa jak zwykle. Ekran pokazuje tylko włączone stacje, które mają co najmniej jeden wybrany miernik. Na ekranie stacje stoją w kolejności z panelu, a w stacji najpierw wejścia, na końcu wyjście. Stacja bez wybranych mierników nie dostaje żadnej dodatkowej pracy.

### Kiedy pokazuje się ekran
- Panel bez ważnej sesji pokazuje ekran mierników, gdy hasło jest ustawione i wybrano co najmniej jeden miernik. Przed ustawieniem pierwszego hasła zawsze jest ekran ustawienia hasła. Gdy nic nie wybrano, jest zwykłe logowanie.
- Po wylogowaniu panel od razu przechodzi na ekran mierników.
- Przycisk **Zaloguj** w prawym górnym rogu otwiera kartę logowania nad miernikami. **Anuluj** albo klawisz Escape wracają do mierników. Po zalogowaniu otwiera się zwykły panel.
- Gdy sesja wygaśnie podczas pracy, panel przechodzi na ekran mierników z otwartą kartą logowania. Rozpoczęte zmiany w edytorze stacji zostają w szkicu, tak jak przy zwykłym logowaniu.
- Gdy zmienisz wybór mierników (zapis stacji) przy otwartym ekranie, ekran sam układa się od nowa w ciągu chwili. Gdy wyłączysz ostatni miernik, ekran zmienia się na zwykłe logowanie.
- Gdy usługa się zatrzyma albo połączenie się zerwie, na górze pojawia się napis „Ponowne łączenie…”, a ekran łączy się sam, gdy tylko może.

### Jak czytać skalę
Skala nie jest w dBFS, tylko **względem poziomu odniesienia**. Poziom odniesienia ustawia się w **Ustawienia…** (rozdział 4), w polu **Poziom odniesienia mierników (0 na skali)**: liczba całkowita od −24 do 0 dBFS, domyślnie −9 dBFS. Podpowiedź w oknie: „−9 dBFS: maksymalny dopuszczalny poziom EBU; −18 dBFS: poziom wyrównania EBU.” Zmiana działa od razu, także na otwartych ekranach.

- **0 na skali to poziom odniesienia.** Wartość na skali to poziom w dBFS minus poziom odniesienia.
- Skala zaczyna się 50 dB pod zerem, a **kończy na szczycie cyfrowym (0 dBFS)**, opisanym „FS”. Przy odniesieniu −9 dBFS szczyt cyfrowy jest więc na +9, przy −18 dBFS na +18, a przy 0 dBFS zero i FS są w tym samym miejscu.
- Segmenty poniżej 0 są zielone. Segmenty od 0 do szczytu cyfrowego są czerwone.
- Podziałki: +9 (FS, gdy to szczyt cyfrowy), +5, 0, −3, −6, −10, −15, −20, −25, −30, −40, −50. Podziałek powyżej szczytu cyfrowego nie ma.
- Różowa lampka nad paskiem to przesterowanie: zapala się, gdy próbka osiągnie −0,1 dBFS lub więcej, i świeci 2 s. To jedyne miejsce, w którym ekran używa różowego koloru.
- Jasna kreska to zatrzymany szczyt.
- Miernik reaguje jak miernik szczytowy: rośnie natychmiast, opada o 20 dB w 1,7 s, a zatrzymany szczyt trzyma 2 s.
- Napis „brak sygnału” pod nazwą i przygaszone paski oznaczają wejście bez pakietów albo wyłączone wejście. Podziałki zostają czytelne.

### Monitor w studiu
Przycisk **Pełny ekran** w prawym górnym rogu przełącza przeglądarkę na pełny ekran. Przy stałym monitorze otwórz adres panelu w przeglądarce w trybie kiosku (pełny ekran, bez pasków i kart; jak go włączyć, opisuje dokumentacja przeglądarki) i zostaw komputer przy monitorze włączony. Ekran sam łączy się ponownie po przerwie w usłudze. Karta przeglądarki, która jest w tle, zamyka podgląd i otwiera go z powrotem po powrocie na kartę.

### Limit ekranów
Usługa obsługuje **16 otwartych ekranów mierników naraz**. Serwer odmawia siedemnastemu ekranowi (503). Ten ekran pokazuje tylko „Ponowne łączenie…” (przeglądarka nie czyta treści odmowy) i próbuje co 10 s, aż zwolni się miejsce. Jedna przeglądarka otwiera najwyżej 6 połączeń z jednym adresem, więc nie otwieraj wielu kart z ekranem na jednym komputerze.

### Jak otworzyć ekran
Otwórz ekran pod **adresem IP** enkodera albo pod **nazwą tego komputera**, np. `http://192.168.1.20:8070` albo `http://ENKODER:8070` (także `http://localhost:8070` na samym enkoderze). Nazwa komputera to jego nazwa sieciowa, taka jak w Windows (Ustawienia → System → Informacje); dozwolone są też `ENKODER.local` i nazwa z domeną biura, np. `ENKODER.firma.local`, o ile komputer należy do tej domeny. Pod inną nazwą DNS (aliasem) panel pokazuje zwykłe logowanie zamiast mierników. To ochrona przed złośliwymi stronami WWW, które mogłyby podszyć się pod enkoder przez własną nazwę domeny.

### Bezpieczeństwo
**Ekran mierników jest publiczny w sieci lokalnej. Każdy komputer, który otworzy adres panelu, widzi nazwy stacji, nazwy wybranych wejść i ich poziomy, bez hasła.** Ekran jest tylko do odczytu i nie pokazuje adresów, portów, SDP, haseł, kluczy, nazw strumieni ani serwerów. **Nie wybieraj wejść, których nazwy są poufne** (nazwa wejścia jest podpisem miernika, więc nadaj wejściu neutralną nazwę). Panel nadal należy ustawić tylko w zaufanej sieci (rozdział 17). Dla ochrony przed złośliwymi stronami WWW ekran odpowiada tylko na adres IP albo nazwę tego komputera (także z `.local` albo z domeną komputera; część „Jak otworzyć ekran”); żądanie z inną nazwą dostaje odmowę 403.

## 14. Statystyki i logi

**Statystyki** (także z menu ikony w zasobniku):
- **Zegar PTP**: stan, rola komputera i to, czy jest masterem, zegar (PTP albo własny), domena, grandmaster, odchyłka, opóźnienie ścieżki, korekta częstotliwości, utraty synchronizacji, korekty skokowe;
- **Usługa**: wersja, czas działania, karta sieciowa, liczby stacji, wejść i strumieni;
- **Stacje**: stan, czas działania, pominięte ramki (powinny zostać na 0);
- **Wejścia**: pakiety, bajty, niedobory, przepełnienia (pakiety odrzucone, m.in. spoza okna czasu: bez synchronizacji PTP rosną stale, rozdział 15), błędy sekwencji, jitter, sygnał;
- **Wejście Icecast**: stan (jak w edycji stacji), format strumienia, **Bufor** w ms (cel 1000 ms), **Korekta** tempa w ppm (najwyżej ±500), **Ponowienia** (ponowne połączenia), **Przepełnienia** (dźwięk odrzucony, gdy bufor urósł ponad 3 s) i **Niedobory** (chwile, gdy bufor był pusty);
- **Strumienie**: stan, wysłane bajty, kb/s, ponowienia, odrzucone dane, ramki odrzucone w kolejce kodera („Ramki: kolejka”) i przez resampler („Ramki: resampler”: błąd albo brak miejsca przy przeliczaniu częstotliwości, powinny zostać na 0), czas obecnego połączenia z serwerem („Połączony”: liczony od nowa po każdym ponownym połączeniu).

**Logi**: ostatnie 500 wpisów usługi, najnowsze na górze. Pełny log jest w `C:\ProgramData\Bounce Encoder\logs\bounce-encoder.log` (tylko dla administratorów).

## 15. PTP, sieć i strojenie Windows

- Rola komputera zależy od ustawienia **Rola PTP** (rozdział 4). W roli **tylko slave** (domyślnej) Bounce Encoder podąża za grandmasterem w wybranej domenie i nigdy nie nadaje zegara. W roli **automatycznej** zostaje masterem tylko wtedy, gdy w sieci nie ma lepszego zegara, a w roli **preferowany master** zgłasza się jako master i wygrywa z zegarami o gorszych priorytetach. O tym, kto jest grandmasterem, decydują priorytety i algorytm BMCA (niższy priorytet wygrywa). **Jeśli masterem sieci ma być Orban, zostaw „tylko slave”**: zła rola albo zbyt niski priorytet może przejąć zegar całej sieci AoIP. Rolę i priorytety zmienia się bez restartu usługi. Pasek stanu na dole panelu pokazuje „PTP: zsynchronizowany”, „synchronizacja…”, „holdover” albo „zegar własny”; gdy komputer jest masterem, pokazuje zielone „PTP: master”, a podpowiedź po najechaniu myszą ma wiersze „Zegar PTP: master: ten komputer” i „Rola: …”. W **Statystyki → Zegar PTP** gdy komputer jest masterem, pole *Stan* ma „master: ten komputer”, *Zegar* „PTP (nadaje ten komputer)”, a *Grandmaster* i *Master* „ten komputer (identyfikator zegara)”; nowe pole *Rola* pokazuje wybraną rolę.
- **Kto jest grandmasterem:** otwórz **Statystyki → Zegar PTP**: pole *Grandmaster* pokazuje identyfikator zegara (*clock identity*) aktualnego grandmastera, a rola i stan pokazują, czy ten komputer jest masterem czy slave'em. Jeśli grandmaster to nie urządzenie, które powinno nim być (np. nie Orban), rola albo priorytety w sieci są złe.
- **Rozwiązywanie problemów z zegarem.** Gdy w Statystykach rosną **Korekty skokowe** (albo **Utraty synchronizacji**), korekta częstotliwości jest duża (kilkaset ppm i więcej) albo opóźnienie ścieżki wynosi **milisekundy** (w sieci lokalnej powinno być w mikrosekundach), grandmaster jest niestabilny albo to nie ten zegar, który miał być. Znajdź to urządzenie po identyfikatorze zegara. **Urządzenia sprzętowe** zwykle tworzą identyfikator z adresu MAC (EUI-48, postać xx-xx-xx-FF-FE-xx-xx-xx): adres MAC to **pierwsze 3 i ostatnie 3 bajty** identyfikatora, bez środkowego FF-FE (np. identyfikator `00-1D-C1-FF-FE-12-34-56` to MAC `00-1D-C1-12-34-56`). Wyszukaj ten MAC w tablicy MAC przełącznika albo w komputerze poleceniem `arp -a` (przy urządzeniu z tej samej podsieci). **BounceAES Master i Bounce Encoder tworzą losowy identyfikator tej samej postaci (z FF-FE w środku), NOWY przy każdym uruchomieniu usługi**, więc nie odpowiada on żadnemu adresowi MAC i nie da się go znaleźć w tablicy MAC ani przez `arp -a`; pokazuje go ich własna zakładka **Statystyki → Zegar PTP** (gdy komputer jest masterem, pola *Grandmaster* i *Master* mają postać „ten komputer (identyfikator)”). Dlatego, jeśli identyfikatora mastera nie widać po adresie MAC albo zmienia się po ponownym uruchomieniu komputera, sprawdź **Statystyki → Zegar PTP** w **każdym** BounceAES Master i Bounce Encoder w sieci: komputer z „master” w polu *Stan* i swoim identyfikatorem w polu *Grandmaster* to ten, którego szukasz. Sprawdź w znalezionym urządzeniu rolę, priorytety i domenę PTP (częsty błąd: drugi komputer z rolą „preferowany master”).
- **Bez synchronizacji PTP odbiór zwykle nie działa.** Bez mastera w sieci (w roli „tylko slave”) albo zanim zegar się zsynchronizuje program liczy czas mediów z własnego zegara komputera (czas systemowy w skali TAI, „zegar własny”). Pakiety AES67 niosą znaczniki czasu na zegarze nadawcy, a wejście przyjmuje tylko pakiety, których czas wypada w oknie od „teraz − opóźnienie odbioru” do „teraz + 0,5 s”. Nadawca na innym zegarze (urządzenie zsynchronizowane z grandmasterem, którego Bounce Encoder nie widzi, albo z własnym zegarem) jest więc odrzucany w całości: w Statystykach rosną **Przepełnienia**, wejście ma stan „brak sygnału”, a stacja nadaje ciszę.
- Zegar własny działa tylko wtedy, gdy nadawca liczy czas tym samym zegarem, np. BounceAES Master bez PTP (też na zegarze własnym) na komputerze z czasem z NTP, a różnica czasu obu komputerów stale mieści się w tym oknie: nadawca najwyżej o opóźnienie odbioru za Bounce Encoderem i najwyżej 0,5 s przed nim. Nawet wtedy przy długiej pracy mogą się zdarzyć pojedyncze uzupełnienia albo odrzucenia pakietów (widoczne w Statystykach). Do pracy na antenie potrzebny jest PTP.
- Gdy pasek pokazuje „zegar własny”, choć master jest w sieci, sprawdź: domenę PTP (Ustawienia… i grandmaster muszą mieć tę samą), wybraną kartę sieciową AoIP (Ustawienia…: zła karta to brak komunikatów PTP), klienta PTP Windows (w32time, poniżej) i zaporę dla portów UDP 319/320 (reguła „Bounce Encoder (AoIP UDP)” przepuszcza każdego nadawcę, rozdział 2; master musi być widoczny na karcie AoIP).
- **Gniazda UDP na karcie AoIP (Windows, od 1.7.0).** Na Windows gniazda odbiorcze enkodera, czyli wejścia AES67, klient PTP (porty 319/320) i nasłuch SAP (9875), są związane z **adresem karty AoIP** (wybranej w Ustawieniach…, albo znalezionej przy ustawieniu „automatycznie”), a nie z `0.0.0.0`. Pakiety, które przychodzą na inne karty komputera, nie docierają do tych gniazd. Efekt: źródło AES67, master PTP albo ogłoszenie SAP w sieci innej niż AoIP **nie jest widoczne**, nawet gdy zapora by je przepuściła. Przy zmianie karty AoIP, a także gdy karta AoIP zniknie i wróci pod tym samym adresem (kabel, przełącznik, sterownik), gniazda są budowane od nowa. Wyjścia (nadawanie AES67 i ogłoszenia SAP) nie zmieniły się: wybierają kartę przez ustawienie karty nadawczej multicastu. Gdy na tym samym komputerze działa też BounceAES Master, multicast (RTP, SAP, komunikaty PTP) dociera do obu programów. Jednak unicastowa odpowiedź Delay_Resp grandmastera na adres karty (port 320) trafia teraz zawsze do Bounce Encodera, więc BounceAES Master na tym komputerze nie mierzy wtedy opóźnienia ścieżki i ma kilkumikrosekundowe przesunięcie, bez utraty synchronizacji i bez ciszy. Na macOS i Linuksie (tylko testy) gniazda zostają na `0.0.0.0`.
- **Klient PTP Windows** (w32time) zająłby porty 319/320. Instalator ostrzega, jeśli jest włączony. Wyłączenie (wiersz poleceń jako administrator):
  `reg add HKLM\SYSTEM\CurrentControlSet\Services\W32Time\TimeProviders\PtpClient /v Enabled /t REG_DWORD /d 0 /f`, potem `net stop w32time && net start w32time`.
- Karta sieciowa AoIP (Menedżer urządzeń → Właściwości → Zaawansowane): *Interrupt Moderation*, *Energy Efficient Ethernet* i *Flow Control* wyłączone; w zarządzaniu energią odznacz „Zezwalaj komputerowi na wyłączanie tego urządzenia”. Plan zasilania: „Wysoka wydajność”.
- Wyłącz Wi-Fi i inne karty w tej samej podsieci co AoIP.

## 16. Diagnostyka

| Objaw | Sprawdź |
|---|---|
| Ikona czerwona, panel się nie otwiera | `services.msc` → Bounce Encoder → Uruchom; log `C:\ProgramData\Bounce Encoder\logs\bounce-encoder.log`; Dziennik zdarzeń (Aplikacja, źródło „Bounce Encoder”) |
| Ikona żółta | panel → Stacje: który strumień nie nadaje albo które wejście nie ma sygnału |
| Ekran mierników się nie pokazuje (jest logowanie) | hasło musi być ustawione i co najmniej jeden miernik wybrany: przełączniki „Na ekranie mierników” i „Wyjście stacji na ekranie mierników” w edycji stacji, stacja włączona; panel musi być otwarty pod adresem IP albo nazwą sieciową komputera enkodera (też z `.local` albo z domeną komputera), a nie pod aliasem DNS (rozdział 13) |
| Ekran mierników pokazuje „Ponowne łączenie…” | usługa się zatrzymała albo zerwano połączenie z komputerem enkodera; może też być otwartych już 16 ekranów, a siedemnasty czeka (rozdział 13) |
| Wejście „brak sygnału” | czy źródło nadaje; SDP (adres, port); wybrana karta sieciowa AoIP (Ustawienia…): od 1.7.0 źródło musi docierać właśnie na tę kartę; IGMP na przełączniku; zapora: reguła „Bounce Encoder (AoIP UDP)” przepuszcza każdego nadawcę (rozdział 2), więc źródło z innym adresowaniem na tym samym przełączniku też jest odbierane. **Jeśli po aktualizacji do 1.7.0 wejścia, PTP albo SAP zamilkły, a źródło na pewno nadaje na kartę AoIP,** zatrzymaj usługę, ustaw w `C:\ProgramData\Bounce Encoder\config.json` `"aoip_bind_card": false` (to dawne, szerokie wiązanie gniazd z wersji 1.6.0), uruchom usługę i zgłoś problem (rozdział 17). Jeśli w Statystykach rosną **Przepełnienia** (pakiety przychodzą, ale są odrzucane): PTP niezsynchronizowany, więc czas źródła i Bounce Encodera się nie zgadza (rozdział 15): domena PTP, karta AoIP, w32time zajmujący porty 319/320, zapora (UDP) |
| Wejście z błędem „nieprawidłowy SDP” | SDP musi opisywać L16/L24, 48 kHz, 1–2 kanały, adres multicast; wklej cały plik |
| Wejście z błędem „dołączenie do grupy …” albo „gniazdo odbiorcze: …” | karta sieciowa AoIP (Ustawienia…) jest rozłączona albo ma inny adres; usługa ponawia próbę sama |
| Trzaski, rośnie licznik niedoborów | zwiększ opóźnienie odbioru wejścia; ustawienia karty sieciowej (rozdział 15) |
| Komputer sam zostaje masterem, a nie ma być albo zegar sieci jest niestabilny (dużo korekt skokowych, korekta częstotliwości, opóźnienie ścieżki w ms) | **Statystyki → Zegar PTP**: rola i grandmaster; ustaw **tylko slave**, jeśli masterem ma być Orban; urządzenie z grandmasterem znajdziesz po identyfikatorze zegara: sprzęt zwykle tworzy go z adresu MAC (pierwsze 3 i ostatnie 3 bajty), ale BounceAES Master i Bounce Encoder używają losowego identyfikatora, nowego przy każdym starcie usługi; gdy nie znajdziesz mastera po MAC albo identyfikator zmienia się po restarcie komputera, sprawdź Statystyki → Zegar PTP w każdym BounceAES Master i Bounce Encoder w sieci (rozdział 15) |
| Strumień albo wejście Icecast „karta sieciowa Icecast niedostępna (adres …)” | karta wybrana w Ustawieniach… → **Karta sieciowa Icecast** nie ma teraz tego adresu: podłącz ją albo wybierz „automatycznie (system)” (rozdział 4); wybrana karta musi mieć trasę do serwera |
| PTP „zegar własny”, choć master jest w sieci | domena PTP (ta sama co w grandmasterze), karta AoIP (Ustawienia…): od 1.7.0 master musi być widoczny na tej karcie, w32time zajmujący porty 319/320 (rozdział 15), zapora (UDP 319/320, rozdział 2); jeśli PTP zamilkło po aktualizacji do 1.7.0: `"aoip_bind_card": false` w `config.json` (wiersz „Wejście »brak sygnału«” wyżej) |
| Strumień z komunikatem błędu | tabela w rozdziale 10 |
| Wyjście AES67 nie nadaje, odbiornik cichy, rosną „Luki”, konflikt adresu | tabela „Rozwiązywanie problemów” w rozdziale 12 |
| Wejście Icecast „brak strumienia: …” | przyczyna jest w stanie wejścia (rozdział 7): „serwer odpowiedział 404” (zły mountpoint), „błędny login (401)”, „nie znaleziono serwera …”, „HTTPS nie jest obsługiwane” (użyj `http://`), „nieobsługiwany format: …” (tylko MP3, AAC w ADTS i FLAC w Ogg), „serwer nieosiągalny” (serwer wyłączony albo odrzuca połączenia); wpisy „Wejście Icecast (…)” w logu; ponowne łączenie samo po 1, 2, 5, potem co 10 s |
| Stacja gra z zapasowego źródła (znaczek **ZAPAS**) | przyczyna w podpowiedzi znaczka i w stanie źródła („brak sygnału AES67”, „cisza na wejściach AES67”, „brak strumienia Icecast”, „cisza w strumieniu Icecast”); wpis „źródło stacji zmienione na …” w logu; stacja wróci sama po **czasie powrotu** (rozdział 7) |
| W Statystykach rosną **Przepełnienia** albo **Niedobory** wejścia Icecast | serwer albo łącze nie dostarcza dźwięku równo (bufor ma urosnąć ponad 3 s albo się opróżnia); jakość łącza, obciążenie serwera Icecast |
| AAC niedostępny | brak `libfdk-aac-2.dll` w folderze programu: zainstaluj ponownie (dotyczy też odbioru AAC na wejściu Icecast; odbiór MP3 potrzebuje `libmp3lame.dll`) |
| Rosną „Odrzucone” w strumieniu | serwer albo łącze nie nadąża: przepustowość wysyłania, obciążenie serwera |
| Rosną „Pominięte ramki” stacji | komputer nie nadąża: obciążenie CPU, liczba strumieni HE-AAC, plan zasilania |
| Panel niedostępny z innego komputera | adres panelu (Ustawienia…, po zmianie restart usługi): domyślnie **karta sieciowa Icecast**, a przy karcie Icecast „automatycznie” panel jest tylko na `127.0.0.1` (ostrzeżenie w oknie Ustawienia, rozdział 4); komputer musi być w sieci karty Icecast, a nie AoIP; zapora (reguła „Bounce Encoder (panel TCP)”), czy to ten sam port (8070). Na tym komputerze panel działa zawsze pod `http://127.0.0.1:8070` |
| Stacja nadaje bez processingu | stan processingu w edycji stacji i jego przyczyna (tabela w rozdziale 11); log (wpisy „Processing stacji „…”: …”) |
| Processing „nie nadąża” | obciążenie procesora w Menedżerze zadań (poniżej 50 %), liczba stacji z processingiem (rozdział 11), plan zasilania, lżejszy preset |
| „Otwórz Stereo Tool” nieaktywne | panel otwarty z innego komputera: otwórz go na komputerze enkodera (pulpit zdalny); processing tej stacji nie działa |
| Interfejs WWW Stereo Tool pyta o hasło | to hasło Stereo Tool tej stacji: **Pokaż hasło** w edycji stacji (rozdział 11) |
| Po starcie usługi processing „wyłączony po awarii usługi” | poprzednie uruchomienie skończyło się awarią albo zabiciem procesu, gdy działał processing (rozdział 11, „Po awarii usługi”): log z poprzedniego uruchomienia, potem **Uruchom ponownie processing** |
| Po starcie część stacji jest wyłączona | plik `config.json` był zmieniany ręcznie i miał błędy: usługa wyłączyła błędne stacje (opis w logu), popraw je w panelu. Plik, którego nie dało się wczytać, ma kopię `config.json.bad` |

Uruchomienie usługi w oknie konsoli (do diagnostyki, po zatrzymaniu usługi Windows, w wierszu poleceń jako administrator):
`"C:\Program Files\Bounce Encoder\BounceEncoder.exe" --console`

Windows czeka na zatrzymanie usługi do 10 s. Jeśli przy zatrzymaniu pojawia się błąd przekroczenia czasu, zapisz, ile trwało, i dołącz log (TESTY.md, rozdział 3).

Przy zatrzymaniu usługi ze stacjami z processingiem log ma wpis „Processing: instancje Stereo Tool (N) nie są usuwane przy zatrzymaniu usługi; pamięć zwalnia zakończenie procesu”. To zamierzone: usuwanie instancji Stereo Tool trwa około sekundy każda, a zakończenie procesu i tak zwalnia ich pamięć, więc usługa zatrzymuje się szybko. Wpis „Stereo Tool nie zakończył pracy w ciągu … s” znaczy, że Stereo Tool zawiesił się w wywołaniu (dołącz log do zgłoszenia) albo że stacja przy zatrzymaniu wciąż czekała na uruchomienie swojego Stereo Tool: uruchomienia idą jedno po drugim, około 1 s każde, więc zatrzymanie usługi zaraz po jej starcie z wieloma stacjami z processingiem też może go dać. Wtedy usługa kończy proces od razu, bez sprzątania pamięci (wpis „wątki Stereo Tool, które nie zakończyły pracy: N — proces kończy się natychmiast …”; pamięć zwalnia system), a zatrzymanie usługi jest zgłaszane normalnie.

## 17. Znane ograniczenia

- **Panel tylko w zaufanej sieci.** Biblioteka HTTP panelu czyta bardzo długie pierwsze wiersze żądań w całości, zanim sprawdzi logowanie. Komputer z dostępem do portu panelu może w ten sposób zająć dużo pamięci usługi. Domyślnie panel nasłuchuje na karcie sieciowej Icecast i na `127.0.0.1`; ustaw kartę sieci administracyjnej jako kartę Icecast albo adres panelu `127.0.0.1` (rozdział 4) i nie wystawiaj portu 8070 do internetu (z zewnątrz tylko przez odwrotne proxy z HTTPS i własnym uwierzytelnieniem). Poprawka przyjdzie z aktualizacją biblioteki, wspólną dla BounceAES Master i Bounce Encoder.
- **Ekran mierników jest publiczny w sieci lokalnej** (rozdział 13): pokazuje nazwy stacji i wybranych wejść oraz poziomy każdemu, kto otworzy adres panelu. Naraz działa najwyżej 16 ekranów. Ekran otwiera się tylko pod adresem IP albo nazwą sieciową tego komputera (także z `.local` albo z domeną komputera); pod aliasem DNS jest zwykłe logowanie.
- Panel obsługuje jedno żądanie na połączenie (zabezpieczenie przed przemycaniem żądań); dla panelu nie ma to odczuwalnego kosztu.
- Brak TLS do Icecasta (także na wejściu Icecast: tylko `http://`), brak metadanych ICY (tytułów) i RDS: to robią inne systemy.
- **Wejście Icecast:** jedno na stację; formaty MP3, AAC/HE-AAC w ADTS i FLAC w Ogg (bez Ogg Vorbis, Opus i AAC w MP4); nie jest miksowane z wejściami AES67; ma zwykle kilka sekund opóźnienia względem AES67, a opóźnienia źródeł nie są wyrównywane (rozdział 7). Przełączenie źródeł to przejście między dwoma różnymi programami.
- **Import konfiguracji** zastępuje całą konfigurację (bez importu pojedynczych stacji), nie przenosi presetów Stereo Tool, hasła do panelu ani roli i priorytetów PTP (te zostają takie, jakie są na tym komputerze), a kopie `config.json.bak-…` zawierają hasła i klucze i nie są usuwane automatycznie (rozdział 4).
- Stereo Tool: tylko processing audio stacji (bez wyjścia FM/MPX, RDS, UECP i okna Stereo Tool), tylko wersja 11.08 dołączona do pełnego instalatora (rozdział 11), tylko na stacji (nie na pojedynczym strumieniu). Interfejs WWW Stereo Tool działa tylko na komputerze enkodera (rozdział 11). Po awarii Stereo Tool trzeba uruchomić ponownie usługę.
- **Processing wybranych wejść** (rozdział 11): stacja ma jeden Stereo Tool, więc wejścia wybrane do processingu przechodzą przez niego razem (jako ich suma), a pozostałe go omijają, bez własnej kompresji i limitera; ich poziom ustawia się gainem wejścia. Nie ma osobnego presetu na wejście.
- Serwer Icecast: nazwa albo adres IPv4 (bez IPv6). **Karta sieciowa Icecast** to adres IPv4 jednej karty (bez wyboru według nazwy karty).
- **Z każdej karty można wybrać tylko jej pierwszy adres IPv4** (zarówno na liście **Karta sieciowa AoIP**, jak i **Karta sieciowa Icecast**). Dodatkowy adres tej samej karty (np. drugi adres IPv4 w Windows) nie jest na liście, a zapis go „ręcznie” przez API jest odrzucany jako „nie ma na tym komputerze”.
- **PTP master** (role „automatyczna” i „preferowany master”) to zegar komputera z Windows: jest mniej dokładny niż sprzętowy grandmaster. Do pracy na antenie masterem powinno być urządzenie sprzętowe (rozdział 15).
- Adres i port panelu zmieniają się dopiero po restarcie usługi (także przesunięcie panelu po zmianie karty Icecast). Panel nie zmienia adresu w trakcie pracy; po zapisie pokazuje komunikat „Nowy adres panelu … zadziała po ponownym uruchomieniu usługi”.
- **Gniazda UDP związane z kartą AoIP (Windows, od 1.7.0)** to inny sposób odbioru niż w 1.6.0 (gniazdo na `0.0.0.0`). Jeśli po aktualizacji wejścia AES67, PTP albo SAP zamilkły, choć źródło nadaje na kartę AoIP, zatrzymaj usługę, w `C:\ProgramData\Bounce Encoder\config.json` dopisz (albo zmień) `"aoip_bind_card": false`, uruchom usługę i zgłoś problem razem z fragmentem logu. Klucz jest domyślnie `true`, nie ma go w panelu i zostaje przy eksporcie, imporcie i każdym zapisie; `false` przywraca wiązanie z 1.6.0 (karta AoIP zostaje kartą, na której enkoder dołącza do grup multicast). Karta AoIP, która zniknie i wróci pod tym samym adresem (kabel, przełącznik, sterownik), jest wykrywana w ciągu około sekundy i gniazda wejść, PTP i SAP są otwierane od nowa (wpis w logu „karta sieciowa … wróciła”); to samo robi panel dla karty Icecast, gdy jego nasłuch się zakończył (ponowna próba co kilka sekund).
- Brak kodeka AAC (pliku `libfdk-aac-2.dll`) wyłącza tylko strumienie AAC (rozdział 9) i odbiór AAC na wejściu Icecast.

## 18. Licencje kodeków i Stereo Tool

Bounce Encoder jest na licencji GPL-3.0-or-later. Kodeki MP3 i AAC oraz Stereo Tool to osobne biblioteki ładowane w czasie pracy; libogg, libFLAC i libsamplerate są wkompilowane w program. Od wersji 1.4 LAME, fdk-aac i libFLAC służą też do **dekodowania** strumienia na wejściu Icecast (nowej biblioteki ani zmiany licencji nie ma):

| Biblioteka | Licencja | Plik |
|---|---|---|
| LAME 3.100 (MP3) | LGPL-2.0-or-later | `libmp3lame.dll` |
| Fraunhofer FDK AAC 2.0.3 (AAC, HE-AAC, HE-AACv2) | licencja Fraunhofer FDK AAC: niezgodna z GPL; AAC jest objęty patentami | `libfdk-aac-2.dll` |
| libogg 1.3.5, libFLAC 1.4.3 | BSD-3-Clause | wkompilowane w `BounceEncoder.exe` |
| libsamplerate 0.2.2 | BSD-2-Clause | wkompilowane |
| Stereo Tool 11.08 (libStereoTool, © Thimeo Holding B.V.) | licencja komercyjna Thimeo, nie GPL; klucz licencji na każdą stację z processingiem | `libStereoTool_64.dll` |

Licencja FDK AAC nie jest zgodna z GPL, dlatego licencja Bounce Encoder ma dodatkowe uprawnienie (GPLv3, sekcja 7), które pozwala łączyć go z fdk-aac i przekazywać razem (LICENCJE.md). **W Bounce instalatora z AAC używasz bez ograniczeń.** Przed przekazaniem go poza firmę sprawdź licencję patentową AAC (licencja Fraunhofera nie obejmuje patentów) albo przekaż pakiet bez `libfdk-aac-2.dll`: MP3 i FLAC działają dalej. 

**Stereo Tool** to biblioteka komercyjna: dołączona do pełnego instalatora dla Bounce (licencjobiorcy). Publiczne repozytorium i pliki budowane na GitHubie jej nie zawierają (rozdział 11, „Instalator bez Stereo Tool”). Każda stacja z processingiem potrzebuje własnej licencji Stereo Tool. Przekazanie instalatora z `libStereoTool_64.dll` poza Bounce wymaga zgody Thimeo, a odbiorca potrzebuje własnych licencji; bez tego pliku program działa jak 1.0, a processing jest niedostępny. Licencja Bounce Encoder ma dodatkowe uprawnienie (GPLv3, sekcja 7) także na połączenie ze Stereo Tool.

Pełne teksty licencji i nota Stereo Tool (`StereoTool-NOTICE.txt`, tylko z pełnym instalatorem) są w folderze programu (`licencje\`), zasady w pliku `LICENCJE.md`.

## 19. Aktualizacja, odinstalowanie, podpisywanie

**Aktualizacja:** uruchom nowy instalator. Zatrzyma usługę i ikonę, wymieni pliki i uruchomi usługę ponownie. Konfiguracja zostaje.

**Co nowego w 1.7.0:** **węższa ekspozycja sieciowa**; konfiguracja i działanie strumieni bez zmian.
- **Zapora** (rozdział 2): zamiast jednej reguły „Bounce Encoder” (każdy protokół, każdy adres) instalator dodaje dwie: **Bounce Encoder (AoIP UDP)** (UDP, bez ograniczenia adresu nadawcy) i **Bounce Encoder (panel TCP)** (TCP). Profile sieci zostają „wszystkie”. Aktualizacja z 1.6.0 usuwa starą regułę. Kolejne aktualizacje zostawiają ustawienia istniejących reguł (poprawiają tylko ścieżkę programu). Źródła w innych podsieciach niż karta AoIP są odbierane jak dotąd.
- **Adres panelu** (rozdział 4): nowa pierwsza opcja **karta sieciowa Icecast**, domyślna dla nowej konfiguracji. Panel jest wtedy w sieci karty Icecast i zawsze także na `127.0.0.1`. Przy karcie Icecast „automatycznie” panel jest tylko na `127.0.0.1`, z ostrzeżeniem w oknie Ustawienia (od razu po wyborze). **Aktualizacja:** zapisane `0.0.0.0` przy wybranej karcie Icecast zmienia się przy starcie na „kartę sieciową Icecast” (panel znika z sieci AoIP; plik `config.json` zmienia się dopiero przy pierwszym zapisie w Ustawieniach…); przy karcie „automatycznie” zostaje `0.0.0.0`; inne adresy zostają. Pierwsze hasło i panel na tym komputerze działają zawsze przez `127.0.0.1`.
- **Gniazda UDP na karcie AoIP** (Windows, rozdział 15): wejścia AES67, PTP (319/320) i SAP (9875) odbierają tylko na karcie AoIP, a nie na wszystkich kartach. Wyjścia bez zmian. To jedyne zawężenie UDP. Gdyby po aktualizacji wejścia, PTP albo SAP zamilkły: `"aoip_bind_card": false` w `config.json` przy zatrzymanej usłudze przywraca wiązanie z 1.6.0 (rozdział 16 i 17).
Numery rozdziałów bez zmian. **Uwaga przy powrocie do 1.6.0:** w `config.json` `http_bind` jest zawsze zwykłym adresem IPv4 (adresem karty Icecast albo `127.0.0.1`), więc 1.6.0 czyta plik bez błędu i zachowuje konfigurację. Klucz `http_bind_icecast` jest dla 1.6.0 nieznany i jest pomijany. Panel w 1.6.0 zostaje pod adresem zapisanym w `http_bind` (adres karty Icecast albo `127.0.0.1`) i nie przesuwa się już razem z kartą Icecast. Jeśli po aktualizacji nie było jeszcze żadnego zapisu w Ustawieniach…, plik ma nadal stare `0.0.0.0` i 1.6.0 uruchamia panel na wszystkich kartach, jak przed aktualizacją. 1.6.0 nasłuchuje tylko na tym jednym adresie, więc przy adresie karty panel nie jest pod `127.0.0.1`. Gdy chcesz go mieć na tym komputerze, ustaw w `config.json` `"http_bind": "127.0.0.1"` albo adres karty administracyjnej. 1.6.0 nie ponawia też próby, gdy karta nie działa przy starcie komputera: panel nie startuje wtedy w ogóle, aż do ponownego uruchomienia usługi po podłączeniu karty (a pod `127.0.0.1` go wtedy nie ma). Żeby mieć panel zawsze, ustaw `"http_bind": "127.0.0.1"`, uruchom usługę ponownie i otwieraj `http://127.0.0.1:8070`. Instalator 1.6.0 nie usuwa reguł zapory z 1.7.0: usuń je ręcznie (`netsh advfirewall firewall delete rule name="Bounce Encoder (AoIP UDP)"` i to samo dla `"Bounce Encoder (panel TCP)"`).

**Co nowego w 1.6.0:** **processing wybranych wejść** (rozdział 11): wiersz **Przetwarzaj:** w sekcji Processing ma teraz przełącznik na każde wejście (**AES 1 · nazwa**, **AES 2 · …**, **AES 3 · …**, **wejście Icecast**), w dowolnej kombinacji, np. tylko AES 1 i Icecast. Gdy wejścia grają jednocześnie (muzyka i mikrofon), zaznaczone idą przez Stereo Tool, a pozostałe omijają go z tym samym opóźnieniem i są dosumowane po nim, bez echa; takie wejścia zwykle będą cichsze od przetworzonych, więc ustaw ich gain (panel podpowiada). Gdy wejścia się zastępują (studio A, studio B, zapas), niezaznaczone gra bez processingu, bez zmiany opóźnienia. Przy obejściu Stereo Tool (błąd, „nie nadąża”, licencja) wszystkie wejścia grają bez processingu, nigdy cisza. Zmiana zaznaczenia na antenie jest płynna (5 ms), bez restartu Stereo Tool i strumieni. Panel pokazuje, co jest przetwarzane (np. „przetwarza: Studio A, Icecast”). Jeden Stereo Tool na stację, więc procesor i liczba licencji bez zmian. Pliki z 1.5 działają bez zmian: stacja z włączonym dawnym „wejścia AES67” ma zaznaczone wszystkie wejścia AES. Eksport i import niosą nowy wybór (rozdział 4). **Uwaga przy powrocie do 1.5:** 1.5 wczytuje plik z 1.6 i przetwarza wtedy wszystkie wejścia AES, gdy zaznaczone jest którekolwiek. Numery rozdziałów bez zmian.

**Co nowego w 1.5.0:** **sieć i zegar PTP** (rozdział 4): sekcja **Sieć i zegar PTP** w Ustawieniach… ma teraz **Rolę PTP** (**tylko slave** domyślnie, **automatyczna**, **preferowany master**) oraz **Priorytet PTP 1** i **2** (0–255, domyślnie 250 i 128; niższy wygrywa). Enkoder może więc sam nadawać zegar PTP, np. w sieci bez sprzętowego grandmastera; gdy jest masterem, wyjścia AES67 nadają, a Statystyki i pasek stanu pokazują rolę. Rola i priorytety zmieniają się bez restartu usługi. **Uwaga:** zła rola może przejąć zegar całej sieci; jeśli masterem ma być Orban, zostaw „tylko slave” (rozdział 15). Nowe ustawienie **Karta sieciowa Icecast** („automatycznie (system)” albo wybrana karta): strumienie Icecast i wejście Icecast łączą się z serwerem z jej adresu; brak karty daje błąd „karta sieciowa Icecast niedostępna (adres …)” i normalne ponawianie; zmiana łączy od nowa tylko Icecast, bez ruszania AES67. Import konfiguracji z kartą Icecast, której nie ma na tym komputerze, ustawia „automatycznie” z ostrzeżeniem. Import nigdy nie zmienia roli ani priorytetów PTP tego komputera (ostrzega, gdy plik ma inne). Rozdział 15 opisuje role, sprawdzanie grandmastera w Statystykach i rozwiązywanie problemów z zegarem. Konfiguracje z 1.4 działają bez zmian (rola „tylko slave”, karta Icecast „automatycznie”). Numery rozdziałów bez zmian.

**Co nowego w 1.4.0:** **wejście Icecast i źródło stacji** (rozdział 7): stacja może odbierać strumień Icecast (MP3, AAC-LC, HE-AAC, HE-AACv2 albo FLAC w Ogg, tylko `http://`) jako drugie źródło, dekodowany w programie, z buforem około 1 s i dopasowaniem do zegara stacji. Źródło główne wybiera się ręcznie, a **przełączanie awaryjne** (domyślnie wyłączone) samo przechodzi na drugie źródło po utracie sygnału (około 2,4 s) albo ciszy (próg −50 dBFS przez 10 s) i wraca, gdy główne gra przez 10 s; progi i czasy są do ustawienia. Wybrane źródło trafia na wszystkie strumienie i na wyjście AES67. **Processing według źródła** (rozdział 11): pole **Przetwarzaj** wybiera, które źródło przetwarza Stereo Tool stacji (AES67, Icecast, oba albo żadne), z płynnym przejściem na strumieniach Icecast przy zmianie źródła (wyjście AES67 ma wtedy jedną krótką przerwę, jak przy włączaniu i wyłączaniu processingu). **Eksport i import konfiguracji** (rozdział 4): cała konfiguracja do pliku JSON, domyślnie bez haseł i kluczy (opcja „Razem z hasłami i kluczami” z ostrzeżeniem), z podglądem przed importem i kopią `config.json.bak-…` (zawiera hasła i klucze, nie jest usuwana automatycznie); hasło do panelu nigdy nie jest eksportowane ani zmieniane. Wejście Icecast ma opcję pokazania na ekranie mierników (rozdział 13). Znaczek wyjścia AES67 na liście stacji nazywa się teraz **Wyjście AES67**, a źródło pokazuje znaczek **Źródło: …**. Stacje i pliki z 1.3 działają bez zmian (wejście Icecast jest wyłączone, processing przetwarza wejścia AES67). Rozdziały od „Strumieni Icecast” w górę mają numery o jeden większe niż w 1.3 (nowy rozdział 7).

**Co nowego w 1.3.0:** **ekran mierników** (rozdział 13): pionowe mierniki stereo wybranych wejść i wyjść stacji na całą wysokość ekranu, widoczne bez logowania, np. na monitorze w studiu. Mierniki wybiera się przełącznikami w edycji stacji („Na ekranie mierników” przy wejściu, „Wyjście stacji na ekranie mierników” przy stacji). Zero skali to **poziom odniesienia** z Ustawień… (domyślnie −9 dBFS, od −24 do 0), czerwone segmenty są nad zerem, a szczyt cyfrowy jest na górze. Przycisk **Zaloguj** otwiera zwykłe logowanie nad miernikami. Ekran jest domyślnie wyłączony, a stacje i panel bez wybranych mierników działają jak w 1.2. Uwaga: ekran widzą wszystkie komputery w sieci lokalnej, więc nie wybieraj wejść o poufnych nazwach. Rozdziały od Statystyk w górę mają numery o jeden większe niż w 1.2. Processing używa **Stereo Tool 11.08** (biblioteka, którą Thimeo publikuje obecnie); pełny instalator zawiera właśnie tę wersję.

**Co nowego w 1.2.0:** **wyjście AES67 stacji** (rozdział 12): każda stacja może nadawać swój gotowy sygnał (ten sam co strumienie Icecast, po Stereo Tool tylko gdy stacja ma processing) jako strumień AES67 L24 48 kHz stereo na adres `239.69.110.N`, z ogłoszeniem SAP i SDP do skopiowania lub pobrania, do nadajnika FM albo kodeka linku. Enkoder zostaje slave'em PTP: czeka na pierwszą synchronizację, a po niej nadaje dalej na podtrzymanym zegarze. Konflikt adresu jest ostrzeżeniem, adres nigdy nie zmienia się sam. Wyjście jest domyślnie wyłączone, a stacje bez niego działają jak w 1.1. Rozdziały od Statystyk w górę mają numery o jeden większe niż w 1.1. Instalator pokazuje polskie litery poprawnie (wcześniej wersja zbudowana na Windows mogła wyświetlać „krzaczki”).

**Co nowego w 1.1.0:** processing **Stereo Tool** (Thimeo 11.07) na stacji (rozdział 11): każda stacja może mieć własny Stereo Tool z presetem `.sts` i własnym kluczem licencji (albo domyślnym z Ustawień…). Presety wgrywa się, pobiera i usuwa w oknie **Presety Stereo Tool…**; strojenie w interfejsie WWW Stereo Tool tej stacji (tylko na komputerze enkodera, `127.0.0.1`) i zapis jako nowy preset. Gdy Stereo Tool nie działa, nie nadąża albo licencja nie obejmuje ustawień, stacja nadaje sygnał bez processingu (nigdy ciszę), a panel pokazuje przyczynę. Interfejs WWW Stereo Tool pyta o własne, losowe hasło (przycisk **Pokaż hasło** w panelu). Funkcje sieciowe Stereo Tool z presetów (strumień, UECP, MicroMPX i inne) są zawsze wyłączone. Po awarii usługi z działającym processingiem stacje startują bez processingu, dopóki się go nie uruchomi ręcznie. Pełny instalator zawiera `libStereoTool_64.dll` (jest większy o około 30 MB, program o około 117 MB); instalator budowany na GitHubie jest bez niej (rozdział 11). Nowa stacja nigdy nie dostaje identyfikatora usuniętej. Stacje bez processingu działają jak w 1.0.4.

**Co nowego w 1.0.4:** poprawki bezpieczeństwa panelu, wspólne z BounceAES Master 1.2.5. Panel odrzuca złośliwie zbudowane zapytania, zanim ktokolwiek się zaloguje: JSON zagnieżdżony głębiej niż 16 poziomów, z więcej niż 10 000 obiektów i tablic, 20 000 wartości albo 2 000 pól w jednym obiekcie dostaje od razu błąd 400 (wcześniej takie zapytanie przed zalogowaniem zajmowało procesor na kilka sekund i dużo pamięci, a po zalogowaniu mogło zatrzymać usługę). Bardzo długie hasła nie obciążają już procesora przy logowaniu. Zapisane hasło, stacje i strumienie zostają bez zmian.

**Co nowego w 1.0.3:** własna ikona z literami **BE** na czarnym kwadracie z różową kropką, żeby nie mylić Bounce Encodera z BounceAES Master (ten ma litery **BA**). Ta sama ikona jest w zasobniku, na skrótach, w instalatorze, na liście aplikacji i w karcie panelu w przeglądarce; plik ikony w folderze programu to teraz `encoder.ico`. W zasobniku stan pokazuje kolorowa kropka w prawym dolnym rogu, z tymi samymi kolorami co wcześniej (rozdział 3). Bez zmian w działaniu.

**Co nowego w 1.0.2:** nowy wygląd panelu, wspólny z BounceAES Master 1.2.3; bez zmian w działaniu. Stan usługi (PTP, wejścia, strumienie, karta sieciowa, czas działania) jest w pasku stanu na dole, nadający strumień ma lampkę **NA ANTENIE**, mierniki są segmentowe, ze skalą dBFS i zapamiętanym szczytem.

**Co nowego w 1.0.1:** blokada logowania działa też przy równoległych próbach: hasła sprawdzane w tej samej chwili liczą się do limitu, więc wiele prób wysłanych naraz nie obejdzie blokady po 5 błędnych hasłach (ani ogólnego limitu 20 błędnych haseł z sieci na minutę).

**Odinstalowanie:** *Ustawienia → Aplikacje → Bounce Encoder → Odinstaluj* albo skrót *Odinstaluj Bounce Encoder* w menu Start. Deinstalator zatrzymuje i usuwa usługę, reguły zapory (wszystkie trzy nazwy), źródło Dziennika zdarzeń, autostart, skróty i pliki programu. Na koniec pyta, czy usunąć konfigurację i logi (`C:\ProgramData\Bounce Encoder`), a potem osobno, czy usunąć presety Stereo Tool (`C:\ProgramData\Bounce Encoder\stereotool\presets`); domyślnie (i przy deinstalacji cichej `/S`) zostaje jedno i drugie. Foldery Stereo Tool stacji (`stereotool\station-…`) należą do konfiguracji i są usuwane razem z nią.

**Podpisywanie plików:** jak w BounceAES Master (INSTALL.md, rozdział 11): `installer\sign.ps1 -Path <folder>` podpisuje pliki `.exe` i `.dll` (także biblioteki kodeków) i instalator własnym certyfikatem firmy. Pomija `libStereoTool_64.dll`: to plik Thimeo i zostaje dokładnie taki, jak go wydał producent (jego SHA-256 jest w `licencje\StereoTool-NOTICE.txt`). Nigdy nie używaj certyfikatu ani nazwy innego producenta.

**Budowanie ze źródeł** (README.md, rozdział o kompilacji): konfiguracja 64-bitowego buildu z kodekami pobiera archiwa źródeł LAME, fdk-aac, libogg i libFLAC (sourceforge.net, github.com, xiph.org, a zapasowo serwery lustrzane deb.debian.org i ftp.osuosl.org; wszystko sprawdzane po SHA-256), więc potrzebuje dostępu do sieci, chyba że kodeki są wyłączone (`-DBAM_WITH_CODECS=OFF`, wtedy bez Bounce Encodera). `-DBAM_CODEC_CACHE=<folder>` zachowuje archiwa i przy kolejnych konfiguracjach używa ich bez sieci. Buildy 64-bitowe pobierają też SDK Stereo Tool (około 360 MB, z download.thimeo.com, sprawdzane po SHA-256; `-DBAM_STEREOTOOL_SDK_ZIP=<plik>` używa zapisanej kopii, `-DBAM_STEREOTOOL_CACHE=<folder>` trzyma pobrane archiwum i przy kolejnych konfiguracjach bierze je stamtąd, `-DBAM_WITH_STEREOTOOL=OFF` buduje bez Stereo Tool). Adres Thimeo nie zawiera wersji: gdy pojawi się nowsza wersja, pobranie nie zgodzi się z sumą i konfiguracja powie, co zrobić (zachowaj kopię archiwum 11.08).

**Pełny instalator (z Stereo Tool).** Pliki programu bierze z artefaktu `BounceEncoder-binaries` z GitHuba (zbudowanego MSVC, bez Stereo Tool) albo z własnego buildu, a bibliotekę z SDK Thimeo. Na Windows z NSIS 3 (PowerShell):

```powershell
# 1. artefakt BounceEncoder-binaries z GitHuba rozpakowany do C:\bounce\binaries
# 2. libStereoTool_1108\lib\Windows\64\libStereoTool_64.dll z Stereo_Tool_Generic_plugin.zip
#    (to samo archiwum co przy budowaniu; z buildu: <build>\_deps\stereotool-sdk\libStereoTool_1108\lib\Windows\64\)
#    skopiowana do C:\bounce\libStereoTool_64.dll; suma musi się zgadzać:
(Get-FileHash -Algorithm SHA256 C:\bounce\libStereoTool_64.dll).Hash   # A918244EC9B3D74174FC66BB1AAC171E04001805DBBAE60F31B2D3B739C3ED8F
# 3. z folderu installer\nsis repozytorium (tej samej wersji co artefakt):
& "${env:ProgramFiles(x86)}\NSIS\makensis.exe" /V2 /DPAYLOAD=C:\bounce\binaries /DWITH_STEREOTOOL=C:\bounce\libStereoTool_64.dll BounceEncoder-setup.nsi
```

Wynik: `installer\nsis\BounceEncoder-setup.exe` (około 33 MB). Na macOS i Linuksie to samo: `makensis -DPAYLOAD=<folder> -DWITH_STEREOTOOL=<plik dll> BounceEncoder-setup.nsi` (sumę sprawdź `shasum -a 256`). `PAYLOAD` może być też folderem 64-bitowego buildu (np. `build-win` albo `build\Release`). Bez `WITH_STEREOTOOL` powstaje instalator bez Stereo Tool, jak na GitHubie. Pełnego instalatora nie wysyłaj do repozytorium ani na publiczne serwery (LICENCJE.md).
