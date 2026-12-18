# Online-Co-op – Stand und Übergabe (2026-12-18)

Zwei Spieler in einer Welt: Host (eigener Spielstand) + Gast. P2P über IPv6, Peer-Suche über WebTorrent-Tracker und STUN wie beim Faraway-Modus (Commit 628e7fb). **Kein** mp-relay-Fallback. Spieldaten bleiben unverändert: alles im Recomp-Code (Hooks), Assets nur als integrierte Mod.

## Anforderungen (von Weslie festgelegt)
- Co-op muss eingeschaltet werden. Der Host bekommt einen 8-stelligen Code (Buchstaben/Ziffern, Groß-/Kleinschreibung egal) und gibt ihn dem Gast, der ihn eingibt. Solange der Code gleich bleibt, verbinden sich beide immer wieder automatisch.
- Vorerst nur 2 Spieler. Crossplay Pikachu ↔ Evoli.
- Beide sollen später dieselbe Welt sehen, auch die Pokémon-Spawns.
- Orden werden **nicht** zum Gast synchronisiert.
- Ist ein nativer zweiter Spieler (echter zweiter Controller) da, pausiert Co-op und stellt danach den vorherigen Zustand wieder her.
- Die Figur wird direkt im Code bewegt, nicht über einen virtuellen Controller-Stick.
- Getestet wird **nur mit dem lokalen Tracker**, damit die öffentlichen nicht geflutet werden.

## Stufenplan
1. Verbinden per Code, der andere Spieler läuft sichtbar mit, Karten-Marker. **Fast fertig.** Es fehlen der Karten-Marker und die Abnahme des F12-Menüs.
2. Richtiges Aussehen: Geschlecht, Kleidung, Items, Partner-Pokémon Pikachu oder Evoli, Begleiter-Pokémon. **Weitgehend fertig** (siehe unten). Offen: Pikachu-Partner im Crossplay prüfen (beide Testspielstände haben Evoli).
3. Das volle Team des anderen sehen, inklusive Spitznamen.
4. Gemeinsame Kämpfe: in der Nähe automatisch Doppelkampf, jeder steuert seine Pokémon; weit auseinander Einzelkämpfe.
5. Geld und NPC-Items gehen an beide. Der Gast bringt sein eigenes Inventar mit und kann Items mitnehmen. Fänge des Gastes landen in seinem eigenen Spielstand, wenn im Team Platz ist, sonst in der PC-Box des Hosts.
6. Der Gast kann die Story des Hosts voranbringen (auch Arenen). Die Logout-Position wird pro Gast und Spielstand gemerkt. Ein Gast, der zum ersten Mal kommt, spawnt neben dem Host.

## Was gebaut ist (Dateien)
- `runtime/hle/coop.c` + `coop.h`: das Hauptmodul.
  - Code-Alphabet ohne 0/O/1/I.
  - Info-Hash `ALGR-coop1-` + 9 Hex-Zeichen von SHA1("AnotherLetsGoRecomp co-op torrent|CODE"). HMAC-SHA1-Schlüssel aus dem Code.
  - Nachrichten HELLO, STATE (20 Hz: Zone, Position, Rotation, Geschwindigkeit, in_field) und BYE.
  - Thread mit 10 ms Takt, Timeout 10 s, Pause bei nativem P2.
  - Spielseite:
    - `field_update_hook` (0x2f8bb0) und `field_requests_hook` (0x2f7a20): Bit 0x10 lässt P2 beitreten, Bit 0x20 (Teleport zu P1) wird gelöscht.
    - P2 tritt einmal pro Verbindung bei. Beim Einschweben bekommt die Figur sofort Position und Rotation des anderen.
    - In einer anderen Zone oder im Menü wird P2 **unter der Welt geparkt** (P1-Position, y-10000). Bei der Rückkehr wird P2 direkt an die richtige Stelle gesetzt.
    - Beim Trennen spielt die animierte Abgangs-Animation (`f_18fdd0`). Ist P2 geparkt, wird sofort per Eject entfernt (dieser Fall ist ungetestet).
    - Bewegung: `drive_p2` mit Lerp und Snap ab 1200 Einheiten; Rotation nach `+0xa0`/`+0xbf0`.
    - Lauf-Animation: Hook auf den Float-Setter des Animators (`0x5f6210`). Für P2s Animator und `fi_move_speed` wird der Wert ersetzt (Geschwindigkeit / 340).
- `runtime/hle/input.c`: virtueller zweiter Controller (npad 1), damit das Spiel P2 zulässt. `input_local_p2_present()` gibt vorerst `false` zurück; **TODO:** einen echten zweiten Controller erkennen.
- `runtime/online.c`: zweiter Announce-Hash für Co-op, STUN, `online_coop_set()`. Co-op läuft auch, wenn „Online“ aus ist.
- `runtime/services/ldn.c`: Pakettyp P_COOP, `lan_coop_send`.
- `runtime/settings.*`: `coop_mode` (0 aus / 1 Host / 2 Gast), `coop_code`, `coop_join`.
- `runtime/ui/settings_ui.mm` (F12 → Multiplayer, Abschnitt „Co-op“): Auswahl Aus/Host/Beitreten, beim Host der Code mit „Kopieren“ und „Neuer Code“, beim Gast ein Eingabefeld, dazu Status und Datenschutzhinweis. Im Spiel geprüft (Host: Code und „connected“ werden angezeigt). Die Breite der Buttons „Kopieren“/„Neuer Code“ ist danach angepasst, aber noch nicht angesehen; die Gast-Ansicht ist noch nicht angesehen.
- `runtime/fnhook.c`: Adressübersetzung Evoli 1.0.0 → Pikachu 1.0.0 für alle Co-op-Adressen. Für die 1.0.2-Builds fehlen die Einträge (die Binaries liegen nicht lokal vor).

## Stufe 2: Aussehen (gebaut 2026-12-18)
- Nachrichten `M_LOOK` (Geschlecht, Name UTF-16, Spielversion, Trainer-Dressup 0x50, Partner-Dressup 0x50) und `M_FOLLOW` (Begleiter draußen ja/nein, dessen PB7-Rohdaten 0xE8 + 0x1C samt Verschlüsselungs-Flags). Beide gehen jede Sekunde raus, das eigene Aussehen bzw. der Begleiter wird alle 0,5 s neu gelesen. `send_msg` erlaubt jetzt 512 Bytes Nutzlast.
- Spielstatus („MyStatus“): `[[[[*GOT 0x15fad08]]+0x98]+0x58]+0x78`. Geschlecht +0x5d, Name +0x90 (13 × UTF-16), Partner-Dressup +0x110, Trainer-Dressup +0x160 (je 0x50: Byte 0 = Geschlecht, dann 8 FNV-1a-Hashes skin, eye, hair, tops, bottoms, shoes, cap, bag).
- Modelle: `f_afc5c0` baut P1 mit Partner-Pokémon (Typ 0x12) aus MyStatus, `f_afc810` baut P2 ohne Partner (Typ 0xf) aus `Spielstandverwaltung+0xc38` (Standard: Mädchen, Startkleidung). Der Hook auf `afc810` ruft stattdessen `afc5c0` auf. Dabei liegen für die Dauer des Aufrufs die Dressups des anderen Spielers im MyStatus, danach werden die eigenen zurückgeschrieben. Zusätzlich wird +0xc38 vor dem Beitritt überschrieben und nach dem Trennen wiederhergestellt. Der Beitritt wartet bis zu 5 s auf den Look. Ändert sich der Look (z. B. Umziehen), verlässt P2 das Spiel und tritt neu bei.
- Begleiter: `f_244920(1)` erzeugt (StartCreatePartner_), `f_244440(1)` entfernt, `f_2462e0(idx,&slot)` liefert den Team-Platz (P2 nativ: Platz des P1-Begleiters + 1, daher das Karpador). Team: `[Verwaltung+0x60]`, Pokémon über `[vtable+0x50](party, slot)` (**nicht** das Array bei +0x58), Begleiter-Platz +0x89, Anzahl +0x88. Kern: `[pp+0x98]`, Daten `+0x10` (0xE8), Teamwerte `+8` (0x1C), Verschlüsselt-Flag `+0x18`.
  - Native Erzeugung für P2 wird abgewiesen. `2462e0(1)` meldet Platz 0, solange beim anderen ein Begleiter draußen ist (sonst entfernt das Spiel unseren), und „keiner“, solange er im Ball ist (sonst baut das Spiel sein Karpador, das ergibt eine Erzeugen-/Entfernen-Schleife und Flackern).
  - `follow_with_data(fn)`: Die Rohdaten von Team-Platz 0 werden kurz gegen die des fremden Begleiters getauscht, `fn(1)` wird aufgerufen, dann wird zurückgetauscht. Das geschieht zweimal: beim Erzeugen (`244920`) und beim Herauskommen aus dem Ball (`2440a0`, StartFollowPartnerAppearFromTheBall_; ohne den Aufruf bleibt der Begleiter im Ball). Beide schlagen das Pokémon über `f_245020(1)` neu nach. Ohne Tausch beim Herauskommen erschien deshalb Knogga (Platz 0). `rt_call_original` umgeht den eigenen Hook, deshalb geschieht der Tausch nicht im Hook.
  - Pro Frame liest `f_303c50` (P2s Steuerung, x2 → Spielerindex) das Pokémon über `245020` und bestimmt daraus das Aussehen des Begleiters. Ein Hook tauscht die Daten auch um diesen Aufruf herum (`follow_tick_hook`); ohne ihn erschien Knogga.
  - **Reiten:** Pokémon mit Kategorie ≠ 0 (`f_246170` aus der Gebietstabelle, z. B. Relaxo) sind Reit-Pokémon: der Spieler sitzt darauf, das Pokémon läuft. Das Spiel erlaubt das nur P1: `303c50` liest direkt nach dem Kategorie-Aufruf (Rücksprung Tick-Start + 0x998, beide Builds) den Spielerindex erneut und verwirft für P2 das Reit-Pokémon (zurück in den Ball). `poke_kind_hook` setzt den Index (lokale Variable des Aufrufers `2f8df0`) nach diesem Aufruf auf 0; `follow_tick_hook` setzt ihn danach wieder auf 1. P2 reitet dann wie P1.
  - Animation beim Reiten: `drive_p2` gibt die Laufgeschwindigkeit (`fi_move_speed`, Index 0) an das Reit-Pokémon (`GET_P_BUDDY(1)`, Modell über +0x3c8 wie beim Spieler) und hält P2 auf 0. `g_speed[2]` übernimmt die Werte, die das Spiel selbst setzen will, für beide Animatoren.
  - **Ereignisgesteuert:** `read_local_follow` läuft jeden Frame; ändern sich Aussehen oder Begleiter (raus/rein, anderes Pokémon), setzt das `look_dirty`, und der Netz-Thread sendet `M_LOOK`/`M_FOLLOW` sofort (sonst jede Sekunde). Beim Empfänger zählt eine Änderung `follow_event` hoch; die 1,5-s-Sperre gegen Schleifen mit dem Spiel gilt dann nicht, ebenso nicht im ersten Frame, in dem P2 im Gebiet ist (Beitritt, Gebietswechsel).
  - **Ankunft:** Der Fall vom Himmel pausiert das Feld (~0,9 s). Die Ankunft endet mit dem ersten Feld-Frame nach einer Lücke ≥ 300 ms (`ARRIVAL_PAUSE_MS`), spätestens nach 3 s. Vorher galt ein fester 6-s-Timer, in dem P2 nicht animiert und kein Begleiter erzeugt wurde.
  - **Gebietswechsel ereignisgesteuert:** `f_b27990` (Pikachu `b279a0`) wird nur aus dem Ausgangs-Zweig der Spieler-Feldsteuerung `f_2facf0` aufgerufen (Tür, Gebietsrand; gefunden per `LARECOMP_FNPROF`-Vergleich Türlauf vs. Weglaufen). `zone_exit_hook` setzt `leaving_at`; der Sender meldet dann sofort `in_field = 0` statt die 3-s-Kulanz für Feldpausen abzuwarten. Gemessen: P2 ist auf der Gegenseite ~30 ms nach dem Türkontakt weg (vorher ~3 s). `leaving` endet, sobald das Feld in einem anderen Gebiet läuft (oder nach 2 s Feld im selben Gebiet: Ausgang abgebrochen). Beim Parken von P2 wird auch sein Begleiter sofort entfernt.
  - Verworfen: ein eigenes Halter-Objekt (eines der 6 leeren Pokémon bei `party+0x58`), das `245020(1)` zurückgibt. Es ist strukturell identisch, trotzdem verschwindet der Begleiter sofort. Das Spiel akzeptiert offenbar nur Pokémon aus dem eigenen Team (Zeigervergleich, vermutlich in `f_303c50`, P2s Steuerung pro Frame).
  - Offen: Wenn das Spiel das Modell bei anderen Gelegenheiten neu aus Platz 0 lädt, erscheint das eigene Pokémon von Platz 0. Ein Absturz trat einmal auf, als zwei Begleiter-Objekte entstanden (nur das erste bekommt einen Besitzer, `+0xab8`).
- Pikachu 1.0.0: `afc5c0→afc5d0`, `afc810→afc820` (per Byte-Muster, addrmap fand sie nicht eindeutig), `244920→2448f0`, `244440→244410`, `724950→7248f0`, `2440a0→244070`, `303c50→303c20`, `246170→246140`, `b27990→b279a0`.
- RE-Hilfen: Ghidra-Projekt `/run/media/weslie/Daten/coop-re/ghidra` (Rohimage, Basis 0x7000000000); dekompilieren mit `./dc <out.c> <addr>…`. `bl.py <addr>` findet Aufrufer. `start2x.sh` mit `EXTRA1`/`EXTRA2` für Env nur in einem der beiden Spiele (z. B. `LARECOMP_HOOK_DUMP`; die Adressen dort sind Rohadressen des jeweiligen Builds).

## Wichtige Erkenntnisse (Evoli 1.0.0, Adressen 0x70…)
- `GET_PLAYER 0x245750(idx)`, `GET_ZONE 0x24a390`, `GET_P_BUDDY 0x24aa00`. Getter geben ihr Ergebnis über x8 zurück und liefern eine Referenz (Refcount bei obj+0x48: vt+0x10 erhöhen, +0x18 freigeben).
- Spielerobjekt: Position +0x90, Positionskopien in `POS_NOW` (coop.c), Rotations-Quaternion +0xa0/+0xbf0, Bewegungsflag +0xc48.
- Animator: `[[[player+0x3c8]+0x60]-0x50]+0x2c0`. Parameter-Suche per FNV-1a-Namenshash (`0x5eda20`), setzen über `0x5eda30`.
- Player2Eject sofort: buddy → `1938c0(buddy+0x1e0)` freigeben, `26cf40(P2)`, dann vt+0x68 auf buddy und auf P2. **Absturzgefahr**, wenn das während eines Zonenwechsels passiert; deshalb das Parken.
- Abstandsprüfung P1–P2 > 3000 in `f_2f7a20`.

## Testumgebung
- Netz-Namespaces lg1 (fd77::11, Pikachu, Host, Code TESTCODE) und lg2 (fd77::12, Evoli, Gast). Bridge lgbr0 mit fd77::1.
- Lokaler Tracker `node tracker.mjs` (ws://[fd77::1]:8000) und `python3 stun.py` ([fd77::1]:3478).
- Start beider Fenster sichtbar: `/run/media/weslie/Daten/coop-re/start2.sh` (Env `EXTRA=…`, setzt `LARECOMP_COOP_LOG=1`). Eingaben per `/tmp/lg<n>/ctl`.
- Build: `make -j24 SHADERC=-lshaderc_shared build/lasrecomp`.
- RE-Werkzeuge in `/run/media/weslie/Daten/coop-re/`: `rdis.py` (Disassembler über eevee.img), `natives.py`, `pikachu.img`; Adressen übersetzen mit `tools/addrmap.py`.
- Debug-Env: `LARECOMP_COOP_DUMP`, `LARECOMP_COOP_ANIMDUMP`, `LARECOMP_COOP_FREE_P2`.

## Nächste Schritte
1. F12-Co-op: Breite der Buttons beim Host und die Gast-Eingabe ansehen.
2. Karten-Marker für den anderen Spieler (Stufe 1 abschließen). Dafür einen Hook am Karten- bzw. Minimap-Zeichnen finden.
3. Kleinigkeiten:
   - Trennen testen, während P2 geparkt ist.
   - Echten zweiten Controller in `input_local_p2_present` erkennen.
   - Kamera: sie bleibt auf P1; mit Weslie klären, ob das so bleiben soll.
4. Stufe 2 Rest: Pikachu-Partner im Crossplay prüfen; prüfen, ob der Begleiter später Daten von Team-Platz 0 liest; Begleiterwechsel beim anderen testen (anderes Pokémon raus / rein).
5. Danach die Stufen 3 bis 6 in dieser Reihenfolge; für „gleiche Welt/Spawns“ müssen der Host-Weltzustand und die Spawns synchronisiert werden.
6. Ganz am Ende, nur wenn Weslie es möchte, einmal mit den öffentlichen Trackern testen. Doku im Vault `LetsGoRecomp/Coop.md` pflegen.
