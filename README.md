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

## Perché BlocksDS e non il "classico" devkitARM/libnds

Il devkitARM/libnds tradizionale **non ha driver per la fotocamera del DSi**.
BlocksDS (SDK moderno, compatibile con libnds) ha aggiunto supporto reale e
funzionante per le due fotocamere. Serve quindi installare BlocksDS:
https://blocksds.skylyrac.net/docs/setup/

## Ottimizzazioni prestazionali

L'ARM9 del DSi gira a 67MHz e **non ha divisione intera hardware**: ogni
`/` o `%` per un numero che non sia una potenza di 2 si traduce in una
routine software lenta (decine di cicli), altrimenti nascosta ma presente
in tutto il codice che gira su ogni singolo pixel. Ho ripassato tutto il
codice con questo in mente:

1. **Tabella LZW con dimensione potenza di 2**: prima 5003 (un primo,
   richiedeva un modulo — cioè una divisione — a ogni confronto nella hash
   table), ora 8192, con maschera bit a bit invece del modulo. Questo è il
   cambiamento con il maggior impatto: la hash table LZW viene consultata
   per ogni singolo pixel di ogni frame durante il salvataggio.
2. **Tabella di lookup per la conversione 5→8 bit** (`LUT5_TO_8`, 32
   valori), al posto della divisione `(v*255)/31` usata su ogni pixel sia
   nell'encoder GIF che in tutti i filtri.
3. **Calcolo della luminanza ad approssimazione**: da `(r*30+g*59+b*11)/100`
   (divisione per 100, lenta) a `(r*77+g*151+b*28)>>8` (shift, immediato) —
   pesi scelti per restare entro una frazione di punto percentuale da
   quelli originali, differenza impercettibile per un filtro stilistico.
4. **Media dei blocchi in Mosaico e ASCII art**: dato che 256 e 192 sono
   entrambi multipli esatti di 8 (la dimensione del blocco), ogni blocco è
   sempre esattamente 8×8=64 pixel — quindi la divisione per il conteggio
   pixel diventa uno shift `>>6` garantito corretto, non un'approssimazione.
5. **Niente più malloc/free ripetuti a ogni frame**: la tabella hash LZW,
   il buffer degli indici colore e i buffer dell'errore di dithering erano
   allocati e liberati per ogni singolo frame (fino a 60 volte per
   salvataggio) — ora sono buffer statici riutilizzati, allocati una sola
   volta.
6. **Offset di riga estratti dai cicli interni** nei filtri (calcolare
   `y*w` una volta per riga invece che per ogni pixel).

Ho rivalidato tutto con gli stessi test già usati in precedenza dopo ogni
cambiamento (confronto pixel-per-pixel con Pillow, test di stress a piena
risoluzione, test del loop oltre la fine del file): **zero regressioni**,
stessi identici file GIF in output (a parte, appunto, la leggerissima e
impercettibile differenza nei pesi di luminanza). Quello che non ho potuto
misurare è il guadagno di velocità reale su hardware — qui posso solo
verificare la correttezza, non cronometrare un ARM9 vero. Se noti ancora
lentezza in qualche punto specifico, fammi sapere dove esattamente (durante
il salvataggio? un filtro in particolare? l'anteprima?) così concentriamo
altri eventuali interventi lì.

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

## Build

```sh
export BLOCKSDS=/opt/blocksds/core      # adatta al tuo percorso di installazione
make
```

Il file `.nds` risultante va copiato sulla SD del DSi (o caricato in un
emulatore).

## Limiti noti / cose da verificare su hardware

- **Delay per-frame nella GIF** (`GIF_DELAY_CS` in `main.c`) è impostato a un
  valore fisso stimato (100ms/frame). Se misuri un frame rate reale diverso
  sull'hardware, aggiornalo per evitare che la GIF appaia più lenta/rapida
  del previsto.
- **RAM**: 60 frame a 256×192×16bit occupano ~5.6MB. Se noti crash o
  instabilità, riduci `MAX_FRAMES`.
- **Palette fissa**: la scelta di un cubo colore fisso invece di una palette
  calcolata sui dati è intenzionale (velocità, semplicità), ma dà una resa
  colore un po' "posterizzata" — che comunque si accorda con l'estetica
  retro richiesta.
- Il disposal method dei frame GIF è impostato su "non disporre" (mantieni il
  frame precedente); dato che ogni frame riempie l'intera area, questo non
  dovrebbe causare artefatti visivi.

## La fotocamera non funziona (schermo nero, "come se non leggesse la camera")

Splash e SD funzionano — bene, vuol dire che il problema è isolato alla
fotocamera. Ho aggiornato il codice con tre cambiamenti e una diagnostica
live, perché senza hardware reale davanti non posso confermare la causa
esatta — non sono riuscito a recuperare il sorgente dell'esempio ufficiale
BlocksDS per un confronto riga per riga, quindi qui si procede per ipotesi
testabili, non per certezza.

**Cosa ho cambiato:**

1. **`lcdMainOnTop()`** — forza lo schermo superiore a mostrare il layer
   video dove scrive la fotocamera, indipendentemente da come TWiLight
   Menu++/Unlaunch avevano lasciato lo stato schermi. Se per qualche motivo
   l'immagine finiva sullo schermo "sbagliato", questo lo risolve.
2. **Canale NDMA cambiato da 0 a 3** — nel caso il canale 0 fosse già
   riservato ad altro sul tuo setup.
3. **Un breve "riscaldamento"** di ~1 secondo dopo `cameraInit()`/
   `cameraSelect()` prima del primo transfer, nel caso il sensore necessiti
   di tempo per attivarsi.
4. **Diagnostica live sullo schermo inferiore**: mentre l'app è in
   esecuzione vedrai una riga tipo `loops:120 active:0 done:120 px0:FC00`.
   Questo ti dice esattamente cosa succede a livello hardware:
   - **`active` resta sempre a 0`** → la fotocamera non sta mai avviando
     davvero un transfer (il problema è in `cameraInit()`/`cameraSelect()`
     o nel core ARM7, non nella logica del loop).
   - **`px0` resta fisso a `FC00`** (il blu che scriviamo prima di
     inizializzare la fotocamera) → nessuno scrive più nulla in quel
     buffer, stessa conclusione di sopra.
   - **`active` sale e `px0` cambia, ma lo schermo resta nero** → il
     problema è nella visualizzazione (bg/schermo), non nella fotocamera
     in sé — a quel punto `lcdMainOnTop()` dovrebbe già averlo risolto, ma
     se non basta fammi sapere questi numeri e continuiamo da lì.

Mandami pure una foto/i numeri che leggi in quella riga — è l'informazione
più utile che posso avere senza accesso diretto all'hardware.

## Framerate di cattura vs velocità di riproduzione

Queste sono due cose separate:

- **SELECT (3/6/12 fps)** controlla quanti frame *reali* vengono catturati
  al secondo — più basso = meno carico sull'hardware e più secondi di
  buffer disponibili prima che la memoria si riempia.
- **La velocità di riproduzione della GIF** è ora fissa e indipendente da
  quel valore (`GIF_PLAYBACK_DELAY_CS` in `source/main.c`, di default
  corrisponde a circa 33 "fps" di riproduzione). Anche catturando a 3fps
  (leggero per la console), la GIF risultante scorre veloce e scattante —
  è l'effetto "accelerato"/particolare richiesto, scollegato dal costo
  reale della cattura.

Per rendere la riproduzione ancora più rapida o più lenta, modifica solo
questo valore (in centesimi di secondo per frame, quindi più basso =
più veloce):
```c
#define GIF_PLAYBACK_DELAY_CS 3 // prova 2 per il massimo, o 5-6 per qualcosa di più morbido
```

## UI ispirata all'app Fotocamera del DSi

Ho provato a implementare pannelli bitmap veri (angoli arrotondati, come
nella reference), ma ho trovato un limite hardware reale: il banco di VRAM
dello schermo inferiore grande abbastanza per un bitmap a piena schermata
16-bit (banco C, 128KB) è già occupato dalla console di testo; l'unico altro
banco disponibile per sfondi sullo schermo inferiore (banco H) è di soli
32KB, troppo poco. Quindi sono tornato alla versione a **solo cambio di
colore di sfondo**, che gira bene:

- **Teal** (come il pulsante "Camera") = pronto, in attesa che tu prema A
- **Corallo/rosa** (come le celle weekend evidenziate nel calendario) = REC
- **Arancione** (come il pulsante "Album") = salvataggio in corso

Per avere vere forme grafiche (pannelli arrotondati, icone) su questo
schermo servirebbe un approccio diverso e più complesso: uno sfondo a tile
(non bitmap) con un piccolo set di tile disegnate a mano (angoli, riempimento)
per costruire i pannelli risparmiando VRAM, invece di un bitmap pixel-per-
pixel. È realizzabile ma è un lavoro via via più elaborato — fammi sapere se
vuoi che ci provi.

## Filtri ispirati alla Game Boy Camera

Premi **R** (fuori da registrazione/salvataggio) per cambiare filtro, ciclando
tra: Normale → GB Cam → GB Verde → Negativo → Mosaico → Contorni → ASCII →
(di nuovo Normale). **Il filtro ora si vede anche nell'anteprima live**,
aggiornata a un ritmo indipendente sia dagli fps di cattura (SELECT) sia dal
refresh della fotocamera stessa — vedi sotto "Architettura doppio buffer".

- **GB Cam**: il filtro principale, ricalca il tratto distintivo della Game
  Boy Camera — non una semplice conversione in scala di grigi, ma una
  riduzione a **4 sole tonalità** con dithering ordinato (matrice di Bayer
  4×4), che è ciò che dava alle sue foto quell'aspetto "a puntini" a bassa
  profondità colore, invece di un grigio uniforme.
- **GB Verde**: la stessa riduzione a 4 livelli con dithering, ma mappata
  sulla palette verde a 4 tonalità dello schermo DMG originale (quello del
  primissimo Game Boy) invece del grigio.
- **Negativo**: inverte i colori — la Game Boy Camera aveva anch'essa questo
  effetto tra i suoi "shutter pattern".
- **Mosaico**: pixelizza a blocchi di 8×8.
- **Contorni**: rilevamento dei contorni semplificato, effetto "a schizzo".
- **ASCII**: converte l'immagine in vera ASCII art — ogni blocco 8×8 diventa
  un carattere scelto da una rampa di densità (` .:-=+*#%@`), disegnato con
  un piccolo font 5×7 fatto a mano (non un font di sistema vero), colorato
  con il colore medio di quel blocco.

Ho verificato visivamente ciascun filtro qui su un'immagine sintetica
(gradiente + strisce) prima di darteli. Quello che non ho potuto verificare
è l'aspetto finale su un vero volto/scena ripresi dalla fotocamera reale —
se qualcosa non convince (soglie troppo aggressive, font ASCII poco
leggibile alla risoluzione dello schermo, ecc.), i valori da aggiustare sono
tutti in cima a `source/main.c`, in ciascuna funzione `filter_*`.

## Info sui file e rinomina (nell'Album)

Dalla lista dell'Album, premi **X** su un file selezionato per vedere le
sue informazioni: peso (in KB) e data/ora di modifica, letti con la
funzione standard `stat()`. Da lì, **A** entra in modalità rinomina.

**Non c'è una tastiera vera** — niente touchscreen da nessuna parte in
questo progetto, e aggiungere la tastiera di sistema del DS sarebbe stato un
cambiamento più grosso e rischioso da fare alla cieca, senza hardware
davanti per testarlo. Ho quindi implementato un editor "vecchio stile" a
soli pulsanti, come inserire il nome in molti giochi retro:

- **SINISTRA / DESTRA**: sposta il cursore sul nome
- **SU / GIÙ**: cambia il carattere alla posizione del cursore (lettere,
  numeri, `_ - .` e spazio)
- **A**: salva (chiama `rename()`) — gli spazi finali vengono tolti
  automaticamente, ed è così che si può rendere un nome più corto di
  com'era: basta trasformare i caratteri di coda in spazi
- **B**: annulla

**Attenzione**: se rinomini un file togliendo l'estensione `.gif` o `.png`,
resterà sulla SD ma non comparirà più nella lista dell'Album al prossimo
avvio (la lista si basa sull'estensione).

**Cosa non ho potuto verificare**: se il filesystem FAT del DSi tramite
libfat popola correttamente la data di modifica (`st_mtime`) per ogni file
— la funzione `stat()` in teoria la fornisce, ma senza hardware davanti non
posso confermare che venga letta con precisione. Se la data mostrata
sembra sbagliata o sempre uguale, fammi sapere.

## Modalità di registrazione (invece dei semplici fps)

Le tre opzioni selezionabili con **SELECT** ora hanno un nome invece di
mostrare solo il numero di fps, che da solo non comunica bene cosa cambia
davvero nella pratica — cioè quanto puoi tenere premuto A prima che il
buffer si riempia (vedi "Controlli" più sopra):

- **STOP-MOTION** (3 fps, ~20 secondi di buffer) — il ritmo più scattato,
  quello che regge di più prima di riempire la memoria
- **CLASSICA** (6 fps, ~10 secondi)
- **FLUIDA** (12 fps, ~5 secondi) — il ritmo più morbido tra i tre, ma
  registri per meno tempo

Il riquadro "IMPOSTAZIONI ATTUALI" mostra sempre la modalità attiva insieme
alla durata di buffer che ti dà, così non devi fare il calcolo a mente.

## Icona e nome dell'app

Il nome mostrato in TWiLight Menu++ e nel file browser di Unlaunch è solo
**"GifCam"** (ho svuotato il sottotitolo nel Makefile). L'icona è quella
che mi hai mandato, ridimensionata a 32×32 pixel — la dimensione standard
per le icone NDS/DSi (`icon.png` nella cartella del progetto,
`GAME_ICON` nel `Makefile`). La conversione di profondità colore (le icone
NDS classiche sono a 16 colori) la fa `ndstool` in automatico durante la
build, non serve preparare l'immagine a mano.

## Due fotocamere (esterna / interna)

Premendo **Y** puoi passare dalla fotocamera esterna (posteriore, quella
usata di default) a quella interna (frontale, sopra lo schermo — la stessa
che l'app originale usa per i selfie) e viceversa. Il cambio richiama
semplicemente `cameraSelect(CAMERA_INNER)` / `cameraSelect(CAMERA_OUTER)` e
scarta l'eventuale trasferimento in corso, così il nuovo fotogramma arriva
subito dalla fotocamera appena selezionata invece di aspettare il timeout
di sicurezza (fino a mezzo secondo). La fotocamera attiva è sempre visibile
nel riquadro "IMPOSTAZIONI ATTUALI" della schermata principale.

## Anteprima più fluida (scollegata dagli fps di registrazione)

L'anteprima si aggiornava solo quando il codice credeva che un fotogramma
fosse "confermato completo" — e dato che quel rilevamento è impreciso (vedi
sopra), nella pratica si affidava quasi solo al timeout di sicurezza ogni
30 cicli, cioè un aggiornamento ogni mezzo secondo circa: da qui la
scattosità.

Ora che lo schermo (`dispBuffer`) non viene più toccato dalla fotocamera —
ci scrive solo il filtro — posso campionare `raw_frame` molto più spesso
**senza aspettare conferma**, ogni 2 cicli principali (~30 volte al
secondo, costante `PREVIEW_REFRESH_INTERVAL` in `source/main.c`, alzala se
sul tuo hardware reale i filtri più pesanti come GB Cam/Mosaico/ASCII
appesantiscono troppo il resto dell'app). Nel peggiore dei casi si legge un
fotogramma leggermente a metà scrittura — ma passando comunque dal filtro
prima di arrivare a schermo, al massimo si vede una leggera sfocatura per
un fotogramma, non il problema di "sfarfallio verso il grezzo" risolto in
precedenza (quello era possibile solo perché la fotocamera poteva
sovrascrivere il buffer stesso mostrato a schermo — ora non può più).

Questo è **completamente separato** dagli fps di cattura (STOP-MOTION /
CLASSICA / FLUIDA, tasto SELECT): quelli continuano a decidere quanti
fotogrammi *distinti* finiscono nella GIF salvata, mentre questo decide
solo quanto spesso si aggiorna quello che vedi mentre inquadri. Puoi
registrare in STOP-MOTION (3fps nella GIF finale) con un'anteprima live
comunque fluida.

## Perché il filtro sembrava accendersi e spegnersi a scatti (e come l'ho risolto per davvero)

Grazie alla tua descrizione precisa ("l'anteprima senza filtro è stabile,
con il filtro si accende e si spegne a scatti") ho potuto individuare la
causa vera, che era diversa da entrambe le cose che avevo corretto prima:

**La causa reale**: sia nella versione a doppio buffer che in quella a
singolo buffer appena precedente, lo schermo mostrava **lo stesso buffer**
in cui la fotocamera scriveva continuamente nuovi fotogrammi grezzi via
DMA. Il codice riusciva a "filtrare sul posto" solo nei momenti in cui
riusciva a rilevare che un fotogramma era completo — ma quel rilevamento è
impreciso (il problema che avevamo isolato fin dall'inizio, quando la
fotocamera sembrava "bloccata"). Nel frattempo, tra un rilevamento e il
successivo, la fotocamera continuava a scrivere fotogrammi grezzi nello
stesso buffer mostrato a schermo — quindi quel che vedevi tornava "normale"
ogni volta che arrivava un nuovo fotogramma, e diventava filtrato solo nei
rari istanti in cui il codice riusciva a intervenire in tempo. Esattamente
lo sfarfallio "a scatti" che descrivi.

**La soluzione corretta**: separare del tutto dove scrive la fotocamera da
cosa viene mostrato a schermo.

- La fotocamera scrive in `raw_frame`, un buffer di **RAM normale** (non
  video) — mai mostrato, la fotocamera può scriverci quanto vuole senza che
  tu te ne accorga.
- Lo schermo mostra un solo buffer video (`dispBuffer`, VRAM banco A —
  esattamente il setup della primissima versione funzionante), che **non
  viene mai toccato dalla fotocamera**: ci scrive solo il codice del
  filtro, copiando/filtrando da `raw_frame` ogni volta che un fotogramma
  fresco è confermato pronto. Non potendo essere sovrascritto dalla
  fotocamera, questo buffer non può più "tornare normale" da solo tra un
  aggiornamento e l'altro.

Ho verificato che questo sia effettivamente possibile prima di implementarlo:
la documentazione ufficiale di BlocksDS mostra che la fotocamera può
scrivere in un buffer di RAM normale (lo dimostra il loro stesso esempio di
scatto a piena risoluzione, che usa un buffer chiamato "yuv" in RAM), quindi
non è un uso improvvisato dell'API.

Un dettaglio tecnico aggiunto per correttezza: dato che ora la fotocamera
scrive in RAM normale (non VRAM), ho dovuto aggiungere un'invalidazione
della cache dati (`DC_InvalidateRange`) prima di leggere quel buffer — la
DMA scrive bypassando la cache della CPU, quindi senza invalidarla il
codice potrebbe leggere dati vecchi invece di quelli appena arrivati.

## Foto singole (PNG)

Un tap veloce di **A** (sotto ~250ms — la soglia è `TAP_THRESHOLD_LOOPS` in
`source/main.c`, modificabile) scatta una foto singola invece di avviare una
registrazione, salvata come PNG con lo stesso filtro attivo nell'anteprima.

Per farlo ho scritto un **encoder PNG minimale** (`source/png_writer.c`) da
zero — nessuna libreria esterna. Usa blocchi DEFLATE "stored" (non
compressi) all'interno di uno stream zlib valido: è pienamente conforme allo
standard PNG (Pillow e qualsiasi altro visualizzatore lo apre normalmente),
semplicemente non comprime i dati — scelta deliberata per tenere il codice
semplice, dato che implementare una vera compressione DEFLATE (LZ77+Huffman)
sarebbe stato un lavoro molto più ampio per un guadagno (file più piccoli)
che qui non è necessario: le foto sono comunque poche centinaia di KB e la
SD ha spazio in abbondanza.

Ho verificato il writer PNG qui confrontando **ogni singolo pixel** (49152 su
49152, zero discrepanze) tra l'output atteso e quello letto da Pillow su
un'immagine di test a piena risoluzione — inclusi i punti in cui lo stream
zlib deve dividersi su più blocchi DEFLATE (succede già alla risoluzione
256×192, che supera il limite di 65535 byte per singolo blocco "stored").

Nota: le foto scattate non compaiono nell'Album (che per ora elenca solo i
file `.gif`) — se vuoi che le mostri anche lì, è un'aggiunta relativamente
semplice, fammi sapere.

## Formato loop della GIF (Classico / Ping-Pong, infinito / ×5)

Premi **L** per cambiare, ciclando tra 4 combinazioni:

- **Classico ∞**: la GIF riparte sempre dall'inizio, per sempre (comportamento
  di prima)
- **Classico ×5**: riparte dall'inizio, ma solo per 5 volte totali, poi si
  ferma sull'ultimo fotogramma
- **Ping-Pong ∞**: va avanti fino all'ultimo frame, poi torna indietro fino
  al primo, poi di nuovo avanti — all'infinito. Tecnicamente, i frame
  catturati vengono codificati come 1,2,3...N,N-1,N-2...2, poi il loop
  ricomincia da 1: così non c'è uno "scatto" o una ripetizione doppia ai
  punti di inversione.
- **Ping-Pong ×5**: stesso avanti-indietro, ma per 5 volte totali

**Nota tecnica sul "×5"**: lo standard GIF (estensione NETSCAPE2.0) non ha un
vero concetto di "5 volte totali" — il valore salvato nel file indica quante
volte ripetere *dopo* la prima esecuzione, quindi per "5 volte totali" scrivo
il valore 4. Ho verificato questa convenzione (è quella seguita dalla
maggior parte dei visualizzatori), ma è un'area storicamente incoerente del
formato GIF: alcuni programmi/sistemi potrebbero mostrare 4 o 6 ripetizioni
invece di 5 esatte. Non è qualcosa che si possa "correggere" dal lato di chi
scrive il file — è un'ambiguità del formato stesso, di pubblico dominio.

## UI riorganizzata per chiarezza

Ho ristrutturato lo schermo inferiore seguendo un principio semplice:
**ogni schermata dell'app segue esattamente la stessa struttura**, così una
volta capita una, si capiscono tutte, anche senza aver letto questo README:

1. **Titolo** — sempre "GifCam DSi"
2. **STATO** — cosa sta facendo l'app in questo momento (PRONTO,
   REGISTRAZIONE, SALVATAGGIO, ALBUM, RIPRODUZIONE), scritto per intero
3. **Area contenuto** — barre di avanzamento, messaggi, liste — cambia da
   schermata a schermata, ma è sempre nella stessa posizione
4. **IMPOSTAZIONI ATTUALI** (solo schermata principale) — fps di cattura,
   filtro e formato loop correnti, sempre visibili, così non devi ricordarti
   cosa hai impostato
5. **CONTROLLI** — cosa fa ogni tasto **in quella schermata specifica**,
   scritto per intero (niente più sigle criptiche come "SEL:FPS")

Ogni tasto ha un ruolo fisso in tutta l'app: **A** conferma/agisce, **B**
annulla/torna indietro, **L/R** cambiano un'impostazione, **START** apre/
chiude l'Album, **SU/GIÙ** navigano le liste. Non cambia significato da una
schermata all'altra.

## Schermata diagnostica dedicata (prima: numeri che rompevano la UI)

I contatori tecnici (`loops`, `active`, `done`, ecc. — usati per capire cosa
fa davvero l'hardware della fotocamera) crescevano all'infinito e, dopo
qualche minuto d'uso, diventavano troppo larghi per la riga: la console
andava a capo, **scorrendo tutta l'interfaccia verso l'alto** e rompendo il
layout. Ora sono spariti dalla schermata principale e vivono in una
schermata dedicata, richiamabile tenendo premuti **L+R insieme** (da e verso
la schermata principale, solo quando non stai registrando). I contatori lì
sono anche a larghezza fissa e "avvolti" a 6 cifre massimo, quindi non può
succedere di nuovo qualunque sia il tempo di utilizzo continuo.

## Foto nella Galleria

L'Album ora mostra anche le foto singole (`.png`), non solo le GIF. Per
farlo ho scritto un **decoder PNG** (`source/png_reader.c`) — finora avevo
solo l'encoder. È volutamente limitato a leggere ciò che il nostro stesso
encoder scrive (blocchi DEFLATE non compressi, filtro di riga sempre
"Nessuno") — non è un decoder PNG generico, e file PNG creati da altri
programmi potrebbero non essere letti. Dato che serve solo per rivedere le
foto scattate da questa stessa app, è un limite accettabile, documentato nel
codice.

Ho verificato il decoder con un round-trip completo: scrittura con
`png_write()`, lettura con `png_read()`, confronto pixel-per-pixel — **zero
discrepanze** su tutti i 49152 pixel di un'immagine di test.

Le foto vengono mostrate come immagine fissa (senza le barre di avanzamento
dell'animazione, che non hanno senso per un'immagine statica); i controlli
restano gli stessi (B torna alla lista, START torna alla fotocamera).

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

## Album (rivedere le GIF salvate)

Premendo **START** dalla schermata principale (solo se non stai registrando)
si entra nell'Album: la lista delle GIF su `sd:/gifcam/`, con lo stesso tema
arancione del pulsante "Album" della reference.

- **SU / GIÙ**: scorri la lista
- **A**: riproduce la GIF selezionata sullo schermo superiore, in loop
- **B**: torna alla lista (dalla riproduzione) o alla fotocamera (dalla lista)
- **START**: torna direttamente alla fotocamera da qualsiasi punto dell'album

Per farlo ho scritto un **decoder GIF** (`source/gif_decoder.c`) da zero,
dato che finora avevo solo l'encoder — legge i file scritti da questo stesso
programma (LZW + palette globale) e li decodifica frame per frame per la
riproduzione. L'ho verificato qui confrontando byte per byte l'output del
decoder con quello di Pillow su file generati dal nostro encoder: zero
discrepanze su tutti i frame testati, incluso un caso a piena risoluzione
(256×192) con contenuto ad alta entropia. Il loop automatico a fine file
(per la riproduzione continua) è testato anche oltre la fine dello stream
reale, senza blocchi.

Quello che **non** ho potuto verificare è l'integrazione nell'app vera e
propria (lettura della cartella sulla SD reale, `opendir`/`readdir`, e il
riutilizzo del buffer della fotocamera per mostrare i frame decodificati) —
la logica di parsing/decodifica GIF è testata a fondo, l'incastro con il
resto del programma su hardware reale no.

## Qualità immagine / palette colori

Aggiornamento su richiesta esplicita: massima fedeltà possibile rispetto a
una foto reale scattata col DSi, accettando qualunque compromesso di
velocità/memoria necessario. Due cambi, entrambi a scapito della velocità di
codifica (accettabile ora che il salvataggio non blocca più l'interfaccia):

1. **Palette adattiva (median-cut)**: invece di una griglia fissa di colori
   arbitraria, la palette a 256 colori viene calcolata analizzando i colori
   effettivamente presenti nei frame catturati in quella sessione (algoritmo
   di quantizzazione a taglio mediano, pesato sulla frequenza dei colori).
   Risultato: tutti i 256 colori disponibili vengono spesi dove servono
   davvero per QUELLA immagine, non sprecati su combinazioni che non
   compaiono mai nella scena.
2. **Dithering Floyd-Steinberg**: ogni pixel non viene semplicemente
   "arrotondato" al colore più vicino in palette (che produce l'effetto
   "poster" a bande nette) — l'errore di quantizzazione viene distribuito ai
   pixel vicini, dando un effetto a trama fine che imita gradazioni di
   colore non rappresentabili con 256 colori fissi. È la stessa tecnica
   usata storicamente per ottenere foto/immagini "fotorealistiche" con
   palette limitate.

Costo: calcolare la palette adattiva e applicare il dithering è più lento
di una palette fissa con arrotondamento diretto. Il calcolo della palette
avviene una sola volta per registrazione (non per frame), quindi al rilascio
di A potresti notare una breve pausa con la scritta "Calcolo palette..."
prima che inizi la barra di salvataggio. Se questa pausa risultasse troppo
lunga su hardware reale, si può ridurre campionando solo una parte dei frame
per calcolare la palette (invece di tutti) — fammi sapere se serve.

## Schermo bianco / errore su hardware reale (TWiLight Menu++)

**Prima cosa da controllare: come l'hai lanciato.** In TWiLight Menu++, i
homebrew "grezzi" come questo vanno lanciati **senza nds-bootstrap** — di
solito premendo **Y** invece di **A** nel launcher (A passa per
nds-bootstrap, pensato per emulare ROM di gioco commerciali con patch
specifiche; può non gestire bene l'accesso diretto e a basso livello a
fotocamera/NDMA fatto da un homebrew scritto da zero). Il messaggio "An error
has occurred" è tipicamente proprio un errore di nds-bootstrap. Prova prima
così, prima di guardare oltre.

**Ho aggiunto una schermata di presentazione** (testo nero su sfondo bianco,
schermo inferiore, nome dell'app) che appare per ~1 secondo **prima** di
qualsiasi codice legato a SD card o fotocamera — è deliberatamente la prima
cosa che main() fa, usando solo le funzioni più semplici e compatibili di
libnds (la console di default). Serve a isolare dove sta il problema:

- **Non vedi nemmeno quella schermata** → il problema è a monte di tutto il
  mio codice: il modo in cui l'hai lanciato (vedi sopra), oppure il binario
  non è compatibile con quel percorso di boot. Non è (ancora) un problema di
  fotocamera.
- **Vedi la schermata, poi si blocca/errore dopo** → il problema è in
  `fatInitDefault()` (inizializzazione SD) o nel codice fotocamera subito
  dopo. A quel punto ha senso provare anche la modalità `DEBUG_NO_CAMERA`
  descritta sotto, per separare "SD" da "fotocamera".

## Modalità debug (isolare la fotocamera dal resto)

Se la schermata di presentazione appare correttamente ma qualcosa dopo si
blocca, apri `source/main.c` e aggiungi questa riga come **prima riga del
file**:
```c
#define DEBUG_NO_CAMERA
```
ricompila (`make`) e rilancia. Questo salta del tutto la fotocamera (ma non
la SD) e disegna un pattern di test a gradiente sullo schermo superiore.

- **Se vedi il pattern**: SD e setup video di base funzionano, il problema è
  specificamente nella fotocamera — a quel punto conviene confrontare con
  l'esempio ufficiale `examples/peripherals/camera` del repo BlocksDS.
- **Se si blocca anche prima del pattern**: il problema è in
  `fatInitDefault()` o nel setup video, non nella fotocamera.

Ricordati di rimuovere quella riga prima di usare l'app per davvero.

Anche su melonDS, ricorda che la fotocamera è emulata solo se melonDS è
configurato in **vera modalità DSi** (BIOS7/BIOS9 DSi, firmware DSi, dump
NAND da una console reale — Config → Sistema → tipo console = DSi) e con una
fonte immagine impostata in Config → Fotocamera. Senza questo, anche il resto
del codice fotocamera non ha modo di funzionare in emulazione.

Il `Makefile` non punta più a un file ARM7 (`arm7_dsi_maxmod.elf`) che non
avevo verificato esistesse — ora usa il core ARM7 di default di BlocksDS, che
secondo la documentazione ufficiale gestisce già la fotocamera DSi tramite il
canale FIFO standard.

## File del progetto

- `source/main.c` — loop principale, gestione input, cattura, salvataggio
- `source/gif_encoder.c/.h` — encoder GIF89a animato autonomo (palette fissa + LZW)
- `Makefile` — build BlocksDS
