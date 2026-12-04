# Bounce Encoder 1.3 — ekran mierników

- **Data:** 2026-12-04
- **Status:** zatwierdzony w rozmowie, do przeglądu pisemnego
- **Dotyczy:** Bounce Encoder (BounceAES Master bez zmian)

## 1. Cel

Panel enkodera ma tryb „ekranu mierników”: pionowe mierniki stereo wybranych sygnałów, z podpisami pod spodem (np. „Input 1”, „Input 2”), na całą wysokość ekranu, jak mierniki konsoli. Ekran pokazuje się, gdy nikt nie jest zalogowany (po wylogowaniu administratora albo po otwarciu panelu bez logowania), więc nadaje się na monitor w studiu lub reżyserce. Logowanie jest pod małym przyciskiem.

Decyzje z rozmowy (2026-12-04):

| Pytanie | Decyzja |
|---|---|
| Co się wybiera | w ustawieniach stacji: każde wejście osobno oraz **wyjście stacji** (sygnał strumieni i AES67, po Stereo Tool, gdy stacja ma processing) |
| Kto widzi ekran bez hasła | **cała sieć lokalna** (każdy, kto otworzy adres panelu); tylko do odczytu |
| Skala | **0 = poziom odniesienia**, czerwone powyżej 0; domyślnie odniesienie **−9 dBFS**, zmiana w Ustawieniach |
| Podpis | nazwa wejścia z ustawień; dla wyjścia stacji „wyjście” |
| Wersja | Bounce Encoder 1.3.0 |

## 2. Zakres

### W zakresie
- Konfiguracja: `InputConfig::meter` (bool, domyślnie false), `StationConfig::meter_output` (bool, domyślnie false), `EncoderConfig::meter_reference_dbfs` (liczba, domyślnie −9, zakres −24…0, krok 1).
- Silnik: migawka poziomów wybranych mierników, odświeżana co 50 ms, czytana bez zerowania; pomiar wyjścia stacji w punkcie, z którego biorą sygnał strumienie.
- HTTP: dwa publiczne adresy tylko do odczytu, `GET /api/meters` (układ) i `GET /api/meters/live` (SSE, 20 razy na sekundę), limit 16 równoczesnych podglądów.
- Panel: ekran mierników zamiast logowania, gdy są wybrane mierniki; przełączniki w edycji stacji; pole poziomu odniesienia w Ustawieniach.
- Dokumentacja (nowy rozdział instrukcji, testy ręczne), testy automatyczne, CI.

### Poza zakresem
- Mierniki strumieni Icecast (to ten sam sygnał co wyjście stacji, po wzmocnieniu strumienia).
- Mierniki głośności (LUFS), korelacji fazy, wskaźniki VU z całkowaniem 300 ms.
- Własne nazwy mierników niezależne od nazw wejść.
- Ograniczenie ekranu do wybranych adresów IP i osobne hasło do ekranu.
- Zmiany w BounceAES Master.

## 3. Wygląd i zachowanie

### Kiedy pokazuje się ekran
- Panel bez ważnej sesji pyta o `GET /api/meters`. Gdy lista mierników nie jest pusta, pokazuje ekran mierników. Gdy jest pusta (domyślnie), pokazuje logowanie albo pierwsze ustawienie hasła, jak dziś.
- Przed ustawieniem pierwszego hasła ekran mierników się nie pokazuje (zawsze ekran ustawienia hasła).
- Po wylogowaniu panel od razu przechodzi na ekran mierników (gdy są wybrane).
- Przycisk „Zaloguj” w prawym górnym rogu otwiera zwykłą kartę logowania (nad ekranem, Escape i „Anuluj” wracają). Po zalogowaniu ładuje się normalny panel, a podgląd mierników się zamyka.
- Wygaśnięcie sesji w trakcie pracy (401) też prowadzi na ekran mierników, z otwartą kartą logowania i zachowanymi szkicami, jak dziś przy logowaniu.

### Układ
- Górny pasek jak w panelu (logo, „ENCODER”), bez zakładek; po prawej „Pełny ekran” i „Zaloguj”.
- Pod nim grupy według stacji, w kolejności stacji z konfiguracji. Nad grupą nazwa stacji (kapitaliki jak nagłówki `h2`). W grupie mierniki w kolejności: wejścia (kolejność wejść), na końcu wyjście stacji.
- Miernik: dwa pionowe paski (L, P) z segmentami LED, między nimi lub obok skala, pod spodem podpis i stan. Paski wypełniają wysokość okna; strona nie przewija się w pionie. Przy wielu miernikach paski się zwężają (minimalna szerokość paska 10 px); gdy nie mieszczą się w poziomie, grupy przewijają się poziomo we własnym kontenerze.
- Skala: od −50 dB względem odniesienia na dole do szczytu cyfrowego (0 dBFS) na górze, czyli przy domyślnym −9 dBFS od −50 do +9. Podziałki: +9 (szczyt cyfrowy, opisany „FS”), +5, 0, −3, −6, −10, −15, −20, −25, −30, −40, −50; podziałki powyżej szczytu cyfrowego nie są rysowane. Przeliczenie: `wartość_skali = dBFS − odniesienie`.
- Kolory (tokeny `common.css`): segmenty poniżej 0 zielone (`--led-green`), od 0 do szczytu cyfrowego czerwone (`--err-fg`), segmenty wygaszone `--led-off`; lampka przesterowania na górze paska w kolorze `--brand` (jedyne miejsce różu, jak w panelu: przesterowanie).
- Stan pod podpisem: „brak sygnału” (wejście bez pakietów albo wyłączone, stacja wyłączona), wtedy pasek przygaszony (opacity jak `.off` w panelu).
- Szerokość 390 px: grupy jedna pod drugą, paski krótsze (ekran mierników jest głównie dla monitorów, ale nie może się rozsypać na telefonie).

### Balistyka (w przeglądarce)
- Wzrost natychmiastowy (do wartości szczytowej z próbki).
- Opadanie 20 dB w 1,7 s (charakterystyka PPM typu IEC 60268-10 typ I w przybliżeniu), liczone w `requestAnimationFrame` od czasu, nie od liczby klatek.
- Zatrzymany szczyt: kreska na najwyższym poziomie z ostatnich 2 s, potem opada razem z balistyką.
- Lampka przesterowania: zapala się, gdy szczyt w próbce ≥ −0,1 dBFS, świeci 2 s od ostatniego przesterowania.
- Przy `prefers-reduced-motion` balistyka zostaje (to dane, nie dekoracja), ale bez przejść CSS.

## 4. Konfiguracja

| Pole | Typ | Domyślnie | Walidacja |
|---|---|---|---|
| `stations[].inputs[].meter` | bool | false | — |
| `stations[].meter_output` | bool | false | — |
| `meter_reference_dbfs` | liczba całkowita | −9 | −24…0; inna wartość = błąd „Poziom odniesienia mierników: od −24 do 0 dBFS” |

- Brak pól w starym `config.json` = wartości domyślne (bez migracji).
- Pola idą przez istniejący zapis konfiguracji (`PUT /api/config` i części), walidację i normalizację jak inne pola.

## 5. Silnik

- Na stację: migawka poziomów `{wejście → [L, P] dBFS, wyjście → [L, P] dBFS, sygnał tak/nie}` tylko dla wybranych mierników, zapisywana co 50 ms przez wątek, który już liczy poziomy (wątek stacji, a dla wyjścia z processingiem wątek procesora). Wartość to szczyt bezwzględny z ostatnich 50 ms, w dBFS, z dolnym ogranicznikiem −120.
- Czytanie migawki nie zeruje niczego; dotychczasowe `take_peaks()` i `/api/status` działają jak dziś (ich okno ~100 ms się nie zmienia).
- Wejście: poziom **przed** wzmocnieniem wejścia (tak jak dzisiejszy miernik wejścia w panelu, czyli sygnał „jak przyszedł”).
- Wyjście stacji: poziom sygnału, który dostają strumienie przed wzmocnieniem strumienia: po Stereo Tool, gdy processing działa (`ProcessingWorker::deliver`), w przeciwnym razie miks stacji. Przy przejściu na sygnał bez processingu (awaria, nie nadąża) miernik pokazuje to, co faktycznie idzie do strumieni.
- Koszt: jedna operacja max na próbkę, dla stacji bez wybranych mierników zero dodatkowej pracy.

## 6. API

### `GET /api/meters` (publiczny, bez sesji)
```json
{
  "version": 7,
  "reference_dbfs": -9,
  "groups": [
    {"station": "Bounce Warszawa", "meters": [
      {"key": "s0i0", "label": "Input 1", "kind": "input"},
      {"key": "s0o", "label": "wyjście", "kind": "output"}
    ]}
  ]
}
```
- Tylko stacje włączone, które mają co najmniej jeden wybrany miernik. `key` jest nieprzezroczysty (indeksy), nie zdradza identyfikatorów stacji.
- Bez SDP, adresów, portów, haseł, kluczy, nazw strumieni i serwerów.
- `version` rośnie przy każdej zmianie konfiguracji, która zmienia układ.
- Przed ustawieniem hasła: `{"groups": []}` (panel pokazuje ustawienie hasła).

### `GET /api/meters/live` (publiczny, SSE)
- Zdarzenie `levels` 20 razy na sekundę: `{"v": 7, "m": {"s0i0": [-23.4, -24.1, 1], "s0o": [-11.0, -10.8, 1]}}`, gdzie trzeci element to sygnał (1/0); wartości z jedną cyfrą po przecinku.
- Gdy `version` się zmieni, serwer wysyła zdarzenie `layout` i zamyka strumień; panel pobiera układ od nowa i łączy się ponownie.
- Limit 16 równoczesnych publicznych strumieni; 17. dostaje 503 z komunikatem po polsku („Za dużo otwartych ekranów mierników (16)”). Panel ponawia po 10 s.
- Strumień kończy się przy zatrzymaniu usługi; panel łączy się ponownie sam (jak `/api/live`).
- Nie sprawdza sesji i niczego nie przedłuża; zalogowany panel nadal używa `/api/live`.

### Bezpieczeństwo
- Oba adresy są wyłącznie do odczytu i przechodzą przez te same zabezpieczenia żądań co reszta (rozmiar nagłówków, jedno żądanie na połączenie); nie przyjmują treści.
- Ujawniają tylko nazwy stacji, nazwy wybranych wejść i poziomy. Instrukcja mówi o tym wprost i zaleca, by nie wybierać wejść, których nazwy są poufne.
- Dopóki nic nie jest wybrane, oba adresy zwracają pusty układ, a panel zachowuje się jak w 1.2.

## 7. Panel administracyjny

- Edycja stacji, wejście: przełącznik „Na ekranie mierników” w treści bloku wejścia.
- Edycja stacji, nowy wiersz w sekcji stacji: przełącznik „Wyjście stacji na ekranie mierników”.
- Ustawienia wspólne: pole „Poziom odniesienia mierników (0 na skali)” z jednostką dBFS i podpowiedzią („−9 dBFS: maksymalny dopuszczalny poziom EBU; −18 dBFS: poziom wyrównania EBU”).
- Lista stacji: bez zmian.
- Logika (przeliczanie skali, podziałki, balistyka) w `logic.js` jako czyste funkcje z testami w `tests/panel/`.

## 8. Testy

- Konfiguracja: domyślne wartości, zapis i odczyt, walidacja zakresu odniesienia, stary plik bez pól.
- Silnik: migawka tylko dla wybranych mierników; czytanie nie zeruje dzisiejszych szczytów; wyjście stacji po Stereo Tool (atrapa biblioteki) i po przejściu na sygnał bez processingu; brak sygnału przy wyłączonym wejściu.
- HTTP: oba adresy działają bez sesji; odpowiedź nie zawiera SDP, adresów, haseł ani kluczy (test szuka ich w treści); tylko wybrane mierniki; przed hasłem pusty układ; `layout` i zamknięcie po zmianie konfiguracji; limit 16 i 503; zamknięcie przy zatrzymaniu.
- Panel: przeliczanie dBFS na skalę i pozycję, podziałki dla odniesień −9, −18, −20, 0; balistyka (opadanie 20 dB w 1,7 s, zatrzymany szczyt 2 s, przesterowanie); wybór ekranu (mierniki / logowanie / ustawienie hasła).
- Zrzuty: 1920 × 1080, 1440 i 390 px, z 1, 4 i 12 miernikami, porównane z resztą panelu.
- Testy ręczne w `ENCODER-TESTING.md`: monitor w studiu przez całą zmianę, wylogowanie, wygaśnięcie sesji, zmiana wyboru przy otwartym ekranie, 17. karta.

## 9. Dokumentacja i wersja

- `ENCODER-INSTALL.md`: nowy rozdział „Ekran mierników” po „Wyjście AES67” (rozdz. 12; dalsze numery +1, z poprawą odwołań w tekście, w instalatorze i w CZYTAJ), „Co nowego w 1.3.0”.
- `ENCODER-TESTING.md`: nowe testy ręczne.
- Wersja 1.3.0 we wszystkich miejscach, w których jest dziś 1.2.0 (version.hpp, klient Icecast, zasoby .rc i manifest, instalator).

## 10. Ustalenia z wdrożenia

- Zdarzenie `layout` kończy strumień poprawnie (kończący fragment odpowiedzi), więc przeglądarka nie zgłasza błędu `ERR_INCOMPLETE_CHUNKED_ENCODING`.
- „Brak sygnału”: przygaszone są tylko segmenty LED (nie skala), żeby podziałki zostały czytelne. Zastępuje to §3 („opacity jak `.off`”).
- Wyłączona stacja nie jest pokazywana na ekranie w ogóle (układ pomija ją), więc „stacja wyłączona” z linii „brak sygnału” w §3 nie występuje; „brak sygnału” dotyczy wejścia bez pakietów albo wyłączonego wejścia.
- Gdy odczyt stanu logowania albo układu zawiedzie przy 401, panel pokazuje zwykłe logowanie (jak w 1.2), a nie pustą stronę. Po „Anuluj” i Escape fokus wraca na przycisk „Zaloguj”.
- Wyjście stacji jest mierzone tylko wtedy, gdy stacja ma wybrane `meter_output` (zero dodatkowej pracy bez wyboru), a świeżość pomiaru jest jawna (`PeakMeter::fresh`).
- Dla odniesienia 0 dBFS podziałka „0” pokrywa się z „FS” i jest rysowana raz (jako FS).
- Panel zawsze wysyła `inputs[].meter`, `meter_output` i `meter_reference_dbfs` przy zapisie; klient API, który ich pomija, przywraca wartości domyślne.
- Poziom miernika to szczyt z ostatnich dwóch okien po 50 ms (stacja i `PeakMeter`), nie z jednego okna: czytnik, który czyta wolniej niż co 50 ms albo z drżeniem zegara, nie gubi żadnego okna, więc krótkie przesterowanie zawsze zapala lampkę. Koszt to najwyżej 50 ms dłuższego trzymania, które ukrywa opadanie 20 dB w 1,7 s. Czytanie nadal niczego nie zeruje, a okno `/api/status` (~100 ms) się nie zmienia.
- Fokus nie przechodzi na „Zaloguj” przy pokazaniu ekranu (pierwsze wczytanie, wylogowanie), żeby na monitorze kiosku nie został widoczny obrys fokusu; wraca tam tylko po „Anuluj” i Escape. Tab nadal dociera do przycisku.
- R11, zaostrzone przez R12 (ochrona przed DNS rebinding, decyzja właściciela 2026-12-04): `GET /api/meters` i `GET /api/meters/live` odpowiadają tylko wtedy, gdy nagłówek `Host` (bez portu, małymi literami) to adres IPv4, adres IPv6 w nawiasach, `localhost`, dokładnie jedna z pojedynczych nazw tego komputera (Windows: nazwa NetBIOS i nazwa hosta DNS; POSIX: nazwa hosta do pierwszej kropki), dokładnie `<nazwa hosta DNS>.local` albo dokładnie `<nazwa hosta DNS>.<własna domena DNS komputera>` (gdy ją ma). Żadne inne przyrostki nie przechodzą (`nazwa.evil.example` jest odrzucone). Nazwy są zbierane raz przy starcie serwera (`platform::computer_names()`). Inaczej 403 z komunikatem „Ekran mierników jest dostępny tylko pod adresem IP albo nazwą tego komputera”. Brak, pusty albo powtórzony nagłówek `Host` też jest odmową. Sprawdzenie jest przed zajęciem miejsca w limicie 16 ekranów. Panel nie wymaga zmiany: nieudane `/api/meters` daje zwykłe logowanie.
