# GifCam — Nintendo DSi

App homebrew: tieni premuto **A** per catturare frame dalla fotocamera esterna del DSi,
rilascia per salvarli come un'unica GIF animata su `sd:/gifcam/`.

## ⚠️ Stato del codice — leggi prima di tutto

- `source/gif_encoder.c` (la parte di codifica GIF, palette + LZW) **è stata
  compilata ed eseguita qui** con un piccolo harness di test (vedi `tests/`),
  e le GIF prodotte sono state validate riaprendole con Pillow — inclusi test
  a piena risoluzione (256×192) con contenuto ad alta entropia che supera più
  soglie di crescita del dizionario LZW. Nel farlo ho trovato e corretto un
  bug reale di sincronizzazione encoder/decoder (il cambio di larghezza dei
  codici scattava un passo troppo tardi, corrompendo lo stream). Quindi questa
  parte ha una base di fiducia solida.
- `source/main.c` (fotocamera, NDMA, input, salvataggio su SD) è stato scritto
  seguendo la documentazione reale di BlocksDS (funzioni `cameraInit`,
  `cameraSelect`, `cameraStartTransfer`, `cameraTransferActive`, `ndmaBusy`,
  `cameraDeinit`), ma **non è stato compilato né testato su hardware reale o
  emulatore in questa sessione** — qui non ho un toolchain ARM/BlocksDS né un
  DSi. Prima di fidarti del comportamento:

1. Compila con BlocksDS installato (vedi sotto).
2. Testa prima su un emulatore (melonDS o DeSmuME, con "DSi mode" abilitato).
3. Se qualcosa nella gestione della fotocamera non si comporta come previsto,
   confronta con l'esempio ufficiale e funzionante:
   `examples/peripherals/camera` nel repo
   [blocksds/sdk](https://codeberg.org/blocksds/sdk) — è il riferimento più
   affidabile per i dettagli fini (timing dei transfer, formato dati esatto).

## Come funziona

- La fotocamera in modalità "preview" cattura a 256×192, formato 16-bit
  ABGR1555, direttamente nella VRAM di un background. È più leggera della
  cattura a piena risoluzione (640×480 YUV), quindi si presta bene a scattare
  tanti frame in sequenza — è anche la risoluzione "nativa" dell'app fotocamera
  di sistema, quindi il risultato ha un look coerente con l'hardware.
- Mentre tieni A, ogni frame di preview completato viene copiato in un buffer
  (fino a **60 frame**, ~5.6MB di RAM — modificabile con `MAX_FRAMES` in
  `main.c`).
- Il framerate reale della GIF è quello che la fotocamera + NDMA riescono a
  sostenere naturalmente — non c'è throttling artificiale. Questo è il "look
  autentico" che avevi chiesto: nessun tentativo di forzare una fluidità che
  l'hardware non ha.
- Al rilascio di A, `gif_encoder.c` quantizza ogni frame su una palette fissa
  a cubo 6×6×6 + rampa di grigi (256 colori totali, nessuna ricerca per
  pixel: veloce anche su un ARM9 senza FPU) e lo comprime con LZW standard
  GIF89a, scrivendo il file direttamente sulla SD via `libfat`.

## Controlli

- **A** (tap veloce, sotto ~250ms): scatta una **foto PNG** (salvata su
  `sd:/gifcam/photo_NNNN.png`), con lo stesso filtro attivo nell'anteprima
- **A** (tenuto premuto oltre ~250ms): registra frame dalla fotocamera nel
  buffer per una GIF
- **A** (rilasciato dopo un hold): salva il buffer come GIF sulla SD
  (`sd:/gifcam/capture_NNNN.gif`)
- **B**: annulla un salvataggio in corso (salva comunque un file valido con i
  frame codificati fino a quel momento) — oppure, a riposo, pulisce eventuali
  frame residui in memoria
- **SELECT**: cambia il framerate della GIF tra 3 / 6 / 12 fps (solo quando
  non stai registrando o salvando)
- **R**: cambia filtro (Normale/GB Cam/GB Verde/Negativo/Mosaico/Contorni/
  ASCII) — si vede sia nell'anteprima live che nella GIF salvata
- **L**: cambia formato di loop della GIF salvata — cicla tra **Classico
  ∞** (in loop per sempre, come prima), **Classico ×5** (si ripete 5 volte e
  si ferma), **Ping-Pong ∞** e **Ping-Pong ×5** (va avanti e poi torna
  indietro, invece di ripartire sempre dall'inizio)
- **START**: apre l'**Album** — la lista delle GIF salvate sulla SD
- **L+R insieme**: apre/chiude la schermata diagnostica (informazioni
  tecniche sulla fotocamera, utili solo per il debug)
- **Y**: cambia fotocamera — esterna (posteriore) / interna (frontale, per i
  selfie), come nell'app Fotocamera originale del DSi
- **X** (dentro l'Album): mostra le informazioni del file selezionato
  (peso, data) e permette di rinominarlo

Durante la registrazione, lo schermo inferiore mostra una barra che si
riempie in base a quanto buffer hai ancora a disposizione (`MAX_FRAMES` = 60
frame, che a 12fps sono ~5 secondi, a 6fps ~10s, a 3fps ~20s). Durante il
salvataggio, un'altra barra mostra l'avanzamento — il salvataggio ora avviene
un frame alla volta per ciclo principale, quindi lo schermo continua ad
aggiornarsi e i tasti restano leggibili per tutta la durata (prima veniva
fatto tutto in un blocco unico, che su questa CPU può richiedere diversi
secondi e sembrava un blocco totale).
