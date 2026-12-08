# Bounce Encoder 1.4 — źródło stacji, wejście Icecast, processing według źródła, eksport i import konfiguracji

- **Data:** 2026-12-07
- **Status:** zatwierdzony w rozmowie, do przeglądu pisemnego
- **Dotyczy:** Bounce Encoder (BounceAES Master bez zmian)

## 1. Cel

1. Stacja ma dwa możliwe **źródła**: swoje wejścia AES67 (ich miks, jak dziś) albo **wejście Icecast** (strumień z serwera Icecast, dekodowany w enkoderze). Wybrane źródło trafia na **wszystkie wyjścia** stacji: strumienie Icecast i wyjście AES67.
2. **Przełączanie awaryjne** (opcja): gdy grające źródło traci sygnał albo milknie, stacja sama przechodzi na drugie i wraca, gdy główne znowu gra.
3. **Processing według źródła**: jeden Stereo Tool na stację, z wyborem, które źródło przetwarza (AES67, Icecast, oba, żadne).
4. **Eksport i import konfiguracji** do pliku, np. żeby przenieść ustawienia na inny komputer z Bounce Encoderem.

Decyzje z rozmowy (2026-12-05 – 2026-12-07):

| Pytanie | Decyzja |
|---|---|
| Processing „na wejściu” | **według źródła stacji**: jeden Stereo Tool na stację, wybór źródeł, które przetwarza |
| Przełączanie źródła | **ręcznie + awaryjnie**: główne źródło wybierane ręcznie, opcjonalne automatyczne przejście na drugie |
| Kiedy awaria | **brak sygnału lub cisza** (domyślnie poniżej −50 dBFS przez 10 s); powrót, gdy główne gra znowu przez 10 s |
| Wejście Icecast | **dekodowanie w enkoderze** (bez zewnętrznych programów), **jedno na stację** |
| Hasła w eksporcie | **do wyboru przy eksporcie**: domyślnie bez haseł i kluczy; opcja „Razem z hasłami i kluczami” z ostrzeżeniem; hasło panelu nigdy |
| Wersja | Bounce Encoder 1.4.0 |

Ustalenie po rozmowie: dekoder MP3 to wbudowany dekoder biblioteki LAME (`hip_decode`, już w `libmp3lame`), a nie osobna biblioteka minimp3 — enkoder nie dostaje nowej zależności.

## 2. Zakres

### W zakresie
- Konfiguracja stacji: `source`, `icecast_input`, `processing.sources` (§4); migracja starych plików bez zmiany zachowania.
- Wejście Icecast: HTTP GET (bez HTTPS, patrz „Poza zakresem”) z opcjonalnym loginem, ponowne łączenie, dekodowanie MP3 (LAME `hip_decode`), AAC-LC/HE-AAC/HE-AACv2 w ADTS (fdk-aac `aacDecoder_*`), FLAC w Ogg (libFLAC + libogg); przepróbkowanie na 48 kHz z dopasowaniem do zegara PTP (libsamplerate, już w projekcie); bufor ~1 s; gain, opóźnienie, miernik.
- Przełącznik źródła w wątku stacji z płynnym przejściem; automat przełączania awaryjnego; log i stan w panelu.
- Processing według źródła; płynne wejście/wyjście z processingu przy zmianie źródła.
- Ekran mierników: miernik wejścia Icecast (opcja `icecast_input.meter`).
- Eksport (`GET /api/config/export`) i import (`POST /api/config/import`, z podglądem i kopią zapasową).
- Panel, dokumentacja (rozdziały instrukcji, testy ręczne), testy automatyczne, CI, wersja 1.4.0.

### Poza zakresem
- HTTPS dla wejścia Icecast (tylko `http://`; komunikat po polsku dla `https://`).
- Formaty inne niż MP3, AAC/HE-AAC (ADTS) i FLAC w Ogg (np. Vorbis, Opus, AAC w MP4/ADIF): czytelny błąd.
- Więcej niż jedno wejście Icecast na stację; Icecast jako zwykłe wejście miksowane z AES67.
- Metadane ICY (tytuły) — odczytywane tylko po to, by je pominąć w strumieniu.
- Osobne processingi na pojedynczych wejściach.
- Import częściowy (wybrane stacje) — import zastępuje całą konfigurację.

## 3. Wygląd i zachowanie (panel)

### Edycja stacji: „Źródło stacji”
- **Główne źródło**: „Wejścia AES67” / „Wejście Icecast”.
- **Przełączanie awaryjne** (przełącznik, domyślnie wyłączone). Pod nim: próg ciszy (domyślnie −50 dBFS, zakres −80…−20), czas ciszy (domyślnie 10 s, 2…120 s), czas powrotu (domyślnie 10 s, 2…600 s).
- Stan: które źródło gra; „na zapasie” z przyczyną („brak sygnału AES67”, „cisza na wejściach AES67”, „brak strumienia Icecast”, „cisza w strumieniu Icecast”).
- Lista stacji: znaczek źródła („AES67” / „Icecast”), wyróżniony „ZAPAS”, gdy stacja gra z zapasowego.

### Edycja stacji: „Wejście Icecast”
- Włączone (przełącznik), adres (`http://host[:port]/mount`), użytkownik i hasło (opcjonalne; hasło jak inne hasła: nie wraca z API), gain (−60…+12 dB), opóźnienie (0–60 s co 0,1 s), „Na ekranie mierników”.
- Stan: „łączy się…”, „gra: MP3 128 kb/s 44,1 kHz stereo”, „brak strumienia: <przyczyna>” (np. „serwer odpowiedział 404”, „nieobsługiwany format: Ogg Vorbis”, „błędny login (401)”, „HTTPS nie jest obsługiwane”), miernik, poziom bufora i korekta tempa w Statystykach.

### Processing
- W sekcji processingu: „Przetwarzaj: ☐ wejścia AES67 ☐ wejście Icecast”. Processing działa, gdy grające źródło jest zaznaczone; przy zmianie źródła płynnie wchodzi lub wychodzi (jak dziś przy włączaniu/wyłączaniu processingu). Stereo Tool zostaje uruchomiony, póki jakiekolwiek źródło jest zaznaczone (bez ponownego startu przy każdej zmianie).

### Ustawienia: „Eksportuj konfigurację…” / „Importuj konfigurację…”
- Eksport: okno z opcją „Razem z hasłami i kluczami” (domyślnie wyłączona; przy włączonej ostrzeżenie: „Plik będzie zawierał hasła do serwerów Icecast i klucze licencji Stereo Tool. Chroń go jak hasło.”). Pobiera `bounce-encoder-<nazwa komputera>-<RRRR-MM-DD>.json`.
- Import: wybór pliku → podgląd (stacje dodane / zmienione / usunięte, zmienione ustawienia wspólne, strumienie, które zostaną wyłączone z braku hasła, ostrzeżenia walidacji) → „Importuj” / „Anuluj”. Po imporcie panel przeładowuje konfigurację; komunikat z nazwą kopii zapasowej.

## 4. Konfiguracja

| Pole (na stację) | Typ | Domyślnie | Walidacja |
|---|---|---|---|
| `source.primary` | `"aes67"` / `"icecast"` | `"aes67"` | `"icecast"` wymaga włączonego `icecast_input` |
| `source.failover` | bool | false | wymaga włączonego `icecast_input` i co najmniej jednego włączonego wejścia AES67 |
| `source.silence_dbfs` | liczba | −50 | −80…−20 |
| `source.silence_s` | liczba | 10 | 2…120 |
| `source.return_s` | liczba | 10 | 2…600 |
| `icecast_input.enabled` | bool | false | — |
| `icecast_input.url` | tekst | "" | gdy włączone: `http://`, host (nazwa ASCII lub IPv4), port 1–65535, ścieżka; ≤ 1024 bajty; `https://` → „HTTPS nie jest obsługiwane” |
| `icecast_input.user` | tekst | "" | ≤ 255 bajtów |
| `icecast_input.password` | tekst (sekret) | "" | ≤ 255 bajtów; w API puste z `password_set`, jak hasła strumieni |
| `icecast_input.gain_db` | liczba | 0 | −60…+12, krok 0,5 |
| `icecast_input.delay_s` | liczba | 0 | 0…60, krok 0,1 |
| `icecast_input.meter` | bool | false | — |
| `processing.sources.aes67` | bool | = stare `processing.enabled` | — |
| `processing.sources.icecast` | bool | false | — |

- `processing.enabled` zostaje jako „processing skonfigurowany” (preset, klucz); processing działa, gdy `enabled` i grające źródło jest w `sources`. Migracja: plik bez `sources` → `aes67 = enabled`, `icecast = false`.
- Brak pól = wartości domyślne; zachowanie starych konfiguracji bez zmian.
- Hasło wejścia Icecast łączone jak hasła strumieni (`merge_passwords`): puste z API = zachowaj zapisane, jeśli adres wskazuje ten sam serwer (host bez względu na wielkość liter + port); inny serwer = trzeba podać hasło ponownie.

## 5. Wejście Icecast — silnik

- **Wątek na wejście** (tylko gdy włączone i stacja działa): HTTP/1.0 GET z `Icy-MetaData: 1`, `User-Agent: Bounce Encoder/1.4.0`, Basic auth gdy jest login; czytanie z limitem czasu 10 s bez danych; pomijanie bloków metadanych ICY (`icy-metaint`). Ponowne łączenie po 1, 2, 5, potem co 10 s; każde zerwanie i powrót w logu (bez powtarzania tego samego błędu częściej niż co 10 min).
- **Rozpoznanie formatu**: z `Content-Type` (`audio/mpeg`, `audio/aac`, `audio/aacp`, `audio/x-aac`, `application/ogg`, `audio/ogg`) i potwierdzenie z pierwszych bajtów (synchronizacja MP3, nagłówek ADTS, `OggS` + `fLaC`). Ogg bez FLAC → „nieobsługiwany format: Ogg <kodek>”.
- **Dekodery**: MP3 — LAME `hip_decode*` (biblioteka ładowana w czasie działania, jak koder); AAC/HE-AAC/HE-AACv2 ADTS — fdk-aac `aacDecoder_*` (ta sama biblioteka co koder); FLAC w Ogg — libFLAC `FLAC__stream_decoder_init_ogg_stream`. Mono → oba kanały; więcej niż 2 kanały → pierwsze dwa. Brak biblioteki kodeka → stan błędu z przyczyną.
- **Dopasowanie do zegara**: zdekodowane próbki → przepróbkowanie libsamplerate (zmienny współczynnik) na 48 kHz → bufor (pierścień) w czasie mediów stacji. Docelowe wypełnienie 1 s; regulator zmienia współczynnik najwyżej o ±500 ppm, bardzo wolno (stała czasowa rzędu minut), żeby nie było słychać zmiany wysokości. Start: odtwarzanie rusza, gdy bufor ma 1 s. Opróżnienie bufora → cisza i stan „brak sygnału”, ponowne napełnienie do 1 s przed wznowieniem (płynne wejście 5 ms). Przepełnienie (> 3 s) → odrzucenie nadmiaru, licznik w Statystykach.
- **Dalej**: linia opóźnienia, gain i miernik jak przy wejściu AES67 (gain i opóźnienie zmieniane płynnie). Miernik przed gainem, jak przy AES67.
- **Sygnał** wejścia Icecast = połączenie aktywne i bufor nie pusty.

## 6. Źródło stacji, przełączanie awaryjne, processing

- Wątek stacji liczy w każdym bloku sygnał AES67 (miks wejść, jak dziś) i sygnał Icecast (gdy wejście włączone). Przełącznik wybiera grające źródło; zmiana = wyciszenie starego i wejście nowego (po 5 ms, jak zmiany opóźnienia), bez trzasku.
- Opóźnienie źródeł nie jest wyrównywane (Icecast ma zwykle sekundy opóźnienia) — przełączenie jest przejściem między różnymi programami.
- **Automat** (część porządkowa silnika, co ~100 ms), osobno dla obu źródeł: `ok` = sygnał (AES67: którekolwiek włączone wejście ma pakiety; Icecast: §5) i poziom powyżej `silence_dbfs` w ostatnich `silence_s` sekundach. Gdy `failover` włączone i grające źródło jest główne, a nie jest `ok` przez `silence_s` (brak sygnału: od razu po 2 s bez pakietów/połączenia), a zapasowe jest `ok` → przełącz na zapasowe. Gdy gra zapasowe, a główne jest `ok` nieprzerwanie przez `return_s` → wróć. Gdy oba nie są `ok` → zostań przy głównym. Każda zmiana w logu z przyczyną.
- **Processing**: gdy processing jest skonfigurowany i grające źródło jest w `sources`, sygnał stacji idzie przez Stereo Tool (jak dziś); w przeciwnym razie omija go. Wejście i wyjście z processingu przy zmianie źródła używa istniejących płynnych przejść (fade, crossfade). Wyjście AES67 i strumienie dostają to, co dziś: sygnał stacji (po processingu, gdy działa).
- **Ekran mierników**: wejście Icecast z `meter = true` jest miernikiem typu `input` z etykietą „Icecast”, kluczem `s<n>c`; wyjście stacji pokazuje grające źródło.

## 7. Eksport i import (API)

- `GET /api/config/export?secrets=0|1` (sesja wymagana): plik w formie pliku konfiguracji z polem `"export": {"version": "1.4.0", "computer": "<nazwa>", "date": "<ISO>", "secrets": bool}`; zawsze bez `password_hash` i bez `next_station_number`; przy `secrets=0` bez haseł strumieni, hasła wejścia Icecast i kluczy Stereo Tool. `Content-Disposition: attachment` z nazwą z §3 (ASCII).
- `POST /api/config/import?dry_run=1` (sesja, treść ≤ 1 MB): parsowanie i walidacja jak `PUT /api/config`; odpowiedź: podgląd (stacje dodane/zmienione/usunięte po identyfikatorach, zmienione ustawienia wspólne, strumienie wyłączane z braku hasła, ostrzeżenia, błędy). Nic nie jest zapisywane.
- `POST /api/config/import` (bez `dry_run`): to samo, potem kopia bieżącego pliku jako `config.json.bak-<RRRRMMDD-GGMMSS>` obok niego, zapis i zastosowanie (jak `PUT /api/config`). Hasła: brakujące uzupełniane z bieżącej konfiguracji według reguły `merge_passwords`; włączony strumień nadal bez hasła → importowany jako wyłączony (w odpowiedzi lista). Hasło panelu zawsze zostaje bieżące. Plik ze starszej wersji (bez nowych pól) → wartości domyślne.
- Ustawienia sieci (adres interfejsu, port panelu) z importu: stosowane, ale panel ostrzega w podglądzie, jeśli zmienia się port panelu lub interfejs.

## 8. Testy

- **Dekodery**: pliki testowe tworzone w teście koderami projektu (MP3 LAME, AAC-LC/HE-AAC/HE-AACv2 fdk-aac, FLAC libFLAC Ogg) → dekodowanie → porównanie z sygnałem (korelacja / poziom), mono i stereo, 44,1/48/32 kHz.
- **Odbiór**: atrapa serwera Icecast na 127.0.0.1 (z testów klienta) jako źródło: poprawny strumień, metadane ICY, zerwanie i ponowne łączenie, 404, 401, `https://`, nieobsługiwany format.
- **Zegar**: strumień nadawany o +200 ppm i −200 ppm szybciej/wolniej niż zegar → bufor stabilny (w granicach ±100 ms od celu) przez kilka minut przyspieszonego testu; brak przepełnień i opróżnień.
- **Przełączanie**: automat jako czysta logika (cisza, brak sygnału, powrót, oba złe, wyłączone `failover`); test silnika: przełączenie bez trzasku i bez powtórzeń próbek na wyjściu; processing wchodzi/wychodzi przy zmianie źródła (atrapa Stereo Tool).
- **Konfiguracja**: domyślne wartości, migracja `processing.sources`, walidacja, łączenie hasła wejścia Icecast.
- **Eksport/import**: z hasłami i bez; plik 1.2/1.3; błędny plik; podgląd bez zapisu; kopia zapasowa; strumienie wyłączane z braku hasła; hasło panelu bez zmian.
- **Panel**: logika (walidacja adresu, podgląd importu), zrzuty 1440/390.
- Testy ręczne w `ENCODER-TESTING.md`: prawdziwy serwer Icecast (MP3, AAC, HE-AAC, FLAC), 24 h na wejściu Icecast (dryf zegara), awaria studia (odłączenie AES67) i cisza, przeniesienie konfiguracji na drugi komputer.

## 9. Dokumentacja i wersja

- `ENCODER-INSTALL.md`: nowe rozdziały „Źródło stacji i wejście Icecast” (po „Wejścia AES67”) i „Eksport i import konfiguracji” (przy Ustawieniach); processing — wybór źródeł; numery dalszych rozdziałów i odwołania poprawione wszędzie (w tym instalator i CZYTAJ); „Co nowego w 1.4.0”.
- `ENCODER-TESTING.md`: nowe testy ręczne.
- Wersja 1.4.0 wszędzie tam, gdzie jest dziś 1.3.0.

## 10. Ustalenia z wdrożenia

Ta część zapisuje, co wdrożenie rozstrzygnęło inaczej albo dokładniej niż §1–9. Gdy tekst różni się od wcześniejszych części, obowiązuje ten rozdział.

### Wejście Icecast
- **FLAC w Ogg** (zamiast `FLAC__stream_decoder_init_ogg_stream` z §5): strumień Ogg jest dzielony na pakiety przez libogg, a pakiety dekoduje natywny dekoder libFLAC. Obie biblioteki są te same co wcześniej (bez nowej zależności). Dekoder jest dzięki temu dekoderem „pchanym”: nie wywołuje zwrotnie czytania z gniazda. Ramka FLAC, której rozmiar bloku albo częstotliwość próbkowania nie zgadza się z nagłówkiem STREAMINFO, jest odrzucana.
- **Limit wyjścia dekodera**: jedno wywołanie `feed()` oddaje najwyżej 65 536 ramek (około 1,4 s przy 48 kHz). Niedekodowane dane zostają w kolejce, a `pending()` mówi, że można dekodować dalej bez nowych bajtów; czytnik woła `feed({})`, póki `pending()` jest prawdą. Limitu błędu zamiast tego nie ma: ucięłby poprawny FLAC z długą ciszą (podramki stałe).
- **Zegar**: dopasowanie robi ten sam `RateController` z rdzenia co dla innych strumieni, ale za 30-sekundowym wygładzeniem poziomu bufora (filtr dolnoprzepustowy w `IcecastInputBuffer`, bez zmian w rdzeniu), żeby bloki serwera po 250–500 ms nie modulowały wysokości dźwięku. Korekta jest ≤ ±500 ppm (około 0,9 centa, nie do usłyszenia), a ustala się w ciągu **kilkudziesięciu minut** (okres własny pętli około 28 min: 50 s w rdzeniu podzielone przez współczynnik 0,03); „stała czasowa rzędu minut” z §5 była celem, nie wymaganiem.
- **Bufor**: czytnik wstrzymuje czytanie z gniazda, gdy bufor ma więcej niż około 1,05 s (cel 1 s plus 50 ms). Odtwarzanie rusza, gdy bufor ma 1 s; nadmiar jest obcinany przy starcie tylko powyżej 1,5 s. Przepełnienie (> 3 s) działa jak w §5.
- **Stan „buforowanie…”** (`state` `"buffering"` w `/api/live`): połączenie dostarcza dźwięk, ale bufor jeszcze nie osiągnął celu 1 s (albo opróżnił się po przerwie w strumieniu), więc nic nie gra i wejście nie ma sygnału. „gra” (`"playing"`) znaczy, że bufor gra. Wcześniej stan „gra” pojawiał się już przy pierwszym zdekodowanym dźwięku.
- **Stan**: błąd i czas do następnej próby to osobne pola (`error` i `retry_in_s` w `/api/live`); panel składa je w jeden tekst („brak strumienia: serwer odpowiedział 404, ponowne łączenie za 5 s”).
- **Użytkownik wejścia Icecast** włączonego wejścia nie może zawierać „:” ani znaków sterujących (inaczej Basic auth się psuje; tę samą regułę mają użytkownicy strumieni).

### Źródło stacji i przełączanie awaryjne
- **Sygnał AES67 dla automatu** to pakiet z ostatnich **250 ms** (przeciążenie `RxStream::has_signal(now, within_ns)` w rdzeniu, dodane bez zmiany starego zachowania). „Brak pakietów przez 2 s” z §6 liczy się więc od ostatniego pakietu (po 250 ms okna sygnał znika, po kolejnych 2 s i kroku części porządkowej co ~100 ms stacja przełącza): przełączenie następuje po około **2,4 s** od utraty pakietów. Gdyby użyć okna 1 s z `has_signal`, trwałoby to o prawie sekundę dłużej.
- **Poziom AES67 dla automatu** to poziom **najgłośniejszego pojedynczego wejścia AES67 przed jego gainem** (ta sama wartość co na miernikach wejść), a nie miks wejść po gainie, jak mówi §6. Skutki: wejście z mocno obniżonym gainem (np. −20 dB) może trzymać AES67 „głośne”, choć miks na antenie jest pod progiem; a ciche wejście z gainem +12 dB może wywołać przełączenie z powodu ciszy, choć miks na antenie jest głośny. Próg ciszy ustawia się więc względem poziomu wejść przed gainem.
- **Oba źródła złe**: przyczyna „brak sygnału na obu źródłach”, stacja zostaje przy głównym.
- **Przyczyna przy źródle** (np. „brak sygnału AES67”) jest pokazywana tylko, gdy stacja gra z zapasowego źródła. Przy głównym jej nie ma.
- **Powody processingu**: `source_bypassed` (grające źródło nie jest wybrane do processingu; Stereo Tool czeka) i `no_source` (processing skonfigurowany, ale nie wybrano żadnego źródła). W panelu: „źródło bez processingu” i „nie wybrano źródła processingu”.
- **Ostrzeżenie „wyjście processingu nie wyciszyło się”** (Stereo Tool, który się zawiesił, jest ponawiany co sekundę) jest zapisywane w dzienniku za pierwszym razem, potem najwyżej raz na **10 minut**, a koniec usterki raz („wyjście processingu wyciszyło się”). Dziennik w pamięci ma tylko 500 wierszy.
- Część porządkowa silnika wykonuje przełączanie w dwóch fazach: wybór trasy pod blokadą silnika, a wszelkie czekanie (np. na ponowne połączenie) poza nią.

### Import
- Stacja z processingiem bez klucza licencji (po łączeniu haseł i kluczy) jest importowana z processingiem **wyłączonym** i ostrzeżeniem; wyszczuplony eksport (bez kluczy) da się więc zawsze zaimportować.
- To samo dotyczy presetu, którego nie ma na tym komputerze: processing tej stacji jest importowany wyłączony, z ostrzeżeniem „brak presetu … na tym komputerze — wgraj go i włącz processing”.
- Włączone wejście Icecast z użytkownikiem, ale bez hasła: ostrzeżenie „wpisz je po imporcie” (wejście jest importowane tak, jak jest).
- Plik bez listy stacji `stations` (nie plik Bounce Encoder) jest odrzucany: „to nie jest plik konfiguracji Bounce Encoder”.
- **Eksport bez haseł** (`secrets=0`) obcina adres wejścia Icecast przed znakiem `?` (i `#`): zapytanie często niesie token dostępu. Pełny eksport (`secrets=1`) zostawia adres bez zmian. Po imporcie takiego pliku token trzeba wpisać ponownie; import nie robi z tym nic szczególnego.
- Klucz licencji jest oceniany **po** normalizacji (przycięciu spacji); klucz z samych spacji liczy się jako brak klucza (już `merge_passwords` traktuje go jak pusty). Reguła „processing bez klucza wchodzi wyłączony” dotyczy skonfigurowanego processingu (`enabled`), niezależnie od wybranych źródeł, bo `validate_config` też żąda klucza dla każdego włączonego processingu. Ostrzeżenie o tym samym kluczu w `config_warnings` dotyczy tylko processingu, który działa (włączony i z wybranym źródłem: wspólna reguła `processing_runs` z `config.hpp`, ta sama co w silniku i w serwerze HTTP).
- Kopia `config.json.bak-…` zawiera **pełną** konfigurację, także hasła i klucze, i nie jest usuwana automatycznie.

### Panel
- Znaczek wyjścia AES67 nazywa się „Wyjście AES67” (nie samo „AES67”), a znaczek źródła „Źródło: AES67” / „Źródło: Icecast”, żeby ich nie mylić.
