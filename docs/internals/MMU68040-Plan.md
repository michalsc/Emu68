---
layout: default
title: MMU 68040 - piano di esecuzione
parent: Emu68 Internals
---

# MMU 68040 con tabelle ombra: piano di esecuzione

Stato al 26/12/2026: provato dal proprietario del fork su PiStorm classic con Raspberry Pi 3A+ e Kickstart 47.115. Funzionano
`mmu.library` 47, `MuScan` e MuForce; le cinque segnalazioni di LawBreaker hanno indirizzi, dati e SR uguali all'esempio della guida di
MuForce. NetBSD 9.3 arriva a `root device:` (non ha un driver per la SD del Pi). Linux 2.2.20 di Debian 3.0 avvia l'installatore da disco
RAM, con shell e programmi in modo utente. Uno script con nove prove (file, pipe, compressione, 1000 giri che
avviano processi, quattro lavori insieme) dà sempre il risultato giusto. Con `81c80c6` i 1000 giri richiedono 23 secondi invece di 205.
Il 27/12/2026, con `f9193f6`, funzionano anche CaffeineOS in RTG e ShapeShifter a MMU accesa.
Non ancora provati: uso prolungato, prestazioni in AmigaOS, FPU e istruzioni con più accessi sotto fault,
altri modelli di Pi e PiStorm.

`mmu.library` non conosce le periferiche del Pi e le rimanda a una pagina vuota, quindi il driver della SD si blocca. Serve in
`ENVARC:MMU-Configuration` (la seconda zona è la memoria VideoCore di un Pi da 512 MB, dopo la fine della memoria Fast):

```
ClearTTx
SetCacheMode 0xF2000000 0x0D000000 Valid CacheInhibit IOSpace
SetCacheMode 0x13600000 0x0CA00000 Valid CacheInhibit NonSerial Imprecise
```

Con una ROM da 2 MB (per esempio CaffeineOS) serve anche la riga seguente. `mmu.library` 47 non marca come ROM la zona A80000-B7FFFF e la
rimanda alla pagina vuota. Il rapporto con CaffeineOS mostra il processore che scorre quella zona fino a BC0002, dopo il ritorno da
`Wait()` nel task di `dwc2usb.device` (A9F8B2). Con la riga, `MuScan` con CaffeineOS e RTG arriva in fondo (27/12/2026).

```
SetCacheMode 0x00A80000 0x00100000 Valid CopyBack ROM
```

Senza questa riga, con CaffeineOS `MuScan` finisce in un Guru (8000 0004).

Con CaffeineOS `MuFastZero ON` non ritorna, e dopo si ferma anche `MuScan`. Dal rapporto (`f29296f`) e dal disassemblato: `mmu.library` conta i
trasferimenti DMA tra `CachePreDMA()` e `CachePostDMA()` e rimanda le modifiche alle tabelle finché ce n'è uno aperto. `MuFastZero` aspetta lì, a
offset 3D68. Il rapporto di `305ce4c` mostra quattro aperture e nessuna chiusura, tutte di BoingTooth: in `src/hw/hw_dma.c` usa
`CachePreDMA()` da sola per scrivere la cache in memoria e `CachePostDMA()` da sola per invalidarla. Il contatore vale 3, cioè -1 più quattro: Emu68
conta giusto. Anche `dwc2usb.device` (0.12 e 0.14, `src/xfer_bulk.c`) non chiude le scritture bulk dirette, ma qui non c'entrava.
Senza BoingTooth `MuFastZero ON` termina (27/12/2026). La correzione di BoingTooth è nel suo commit `8d1d6ee`, non ancora provata su hardware.
Il blocco di ShapeShifter con `REMAP8K` è un caso a parte: la guida di `mmu.library` dice che non sono compatibili.

Senza seriale, un kernel compilato con `ENABLE_MMU040_REPORT=ON` mostra a schermo un rapporto dopo un errore fatale o premendo
Ctrl + Help. Si ferma anche a MMU accesa su address error e istruzione illegale, e mostra codice, task e stack. Su HDMI elenca anche i task di Exec.
Poi la macchina resta ferma. I tasti funzionano finché il software 68k legge la tastiera.

Il piano nasce dalla lettura dei sorgenti, dal manuale MC68040UM, da WinUAE e QEMU e dalla
[issue 274](https://github.com/michalsc/Emu68/issues/274).

Differenze del codice rispetto al testo che segue:

- L'interprete è compilato due volte (`EMU68_MMU_INTERPRETER`): la seconda copia si usa solo con MMU attiva. Quella normale non cambia
  comportamento, salvo che TC.E ora si può accendere. L'immagine cresce di circa 3,5 MB.
- Il ciclo con MMU attiva sta in `src/M68k_MMULoop.c`, la gestione dei data abort in `src/aarch64/mmu_abort.c`.
- La finestra kernel (`M68K_PHYS_WINDOW`) mostra tutta la mappa principale sotto 4 GB, non solo le periferiche.
- PFLUSHAN svuota per intero ogni spazio che contiene voci non globali.
- Le unità JIT si riusano se il codice all'indirizzo logico è uguale, anche in un'altra pagina fisica. CPUSH/CINV di una pagina confronta il
  checksum della pagina: se è uguale non succede nulla. Utente e supervisore hanno epoche separate.
- Un'unità può usare codice di al massimo quattro pagine, tutte annotate nel suo record. SR, FPCR e FPSR modificati restano nei registri
  temporanei: dopo un fault si riprendono da lì. Con SysInfo la versione `81c80c6`, che si fermava a ogni confine di pagina, perdeva il 26%
  in Dhrystone a MMU accesa (716.824 contro 973.825). Con `4351c34` la perdita è del 6% (919.389); MFLOPS uguali (1095 contro 1096),
  Chip 1,00 contro 1,07. LawBreaker e le nove prove in Linux danno ancora il risultato giusto (prove 6, 7 e 8: 11, 23 e 10 secondi).
  Senza `ENABLE_MMU040_REPORT` (tre misure) la perdita in Dhrystone è del 2,3% (955.270 contro 978.126); Chip è sempre 1,00 contro 1,07.
- Gli accessi al bus 68k più comuni hanno un percorso breve in `mmu_abort.c`, per ridurre la perdita su Chip: con
  `049105b` è tornato a 1,07, come a MMU spenta. Le coppie di registri restano due accessi separati da 0xA00000 in su, perché INTENA e
  INTREQ sono seguiti in base all'indirizzo scritto. Con `594ea1a` SysInfo, LawBreaker, le nove prove in Linux e l'uso normale sono a posto.
- Con MMU attiva e cache istruzioni spenta (CACR.IE=0) si usa sempre l'interprete.
- Nel frame, i bit CCR che il JIT non calcola perché nessuna istruzione seguente li usa possono non essere aggiornati.

## 0. Regole del fork

Il lavoro si svolge in un fork proprio, sul ramo `mmu` creato da `1_1_wip`. Il proprietario del fork ha tolto da `AGENTS.md` il
divieto sulla MMU 68040 e ha autorizzato le modifiche previste da questo piano alle parti elencate in "Ask first" (JIT, eccezioni,
MMU/cache, mappa di memoria).

Il progetto originale mantiene il divieto: questo lavoro non va proposto lì come PR senza un accordo con il manutentore. EL2 resta
riservato anche nel fork: il manutentore prevede due stadi, EL2 per la memoria di Emu68/PiStorm ed EL1 per le tabelle 68040 tradotte.
L'architettura di questo piano usa solo EL1 e resta compatibile con quel progetto (sezione 2).

## 1. Obiettivo

| Incluso | Escluso |
|---|---|
| TC, URP, SRP, ITT0/1, DTT0/1, MMUSR; pagine da 4K e 8K | MMU 68030/68851 e 68060 |
| PFLUSH, PFLUSHN, PFLUSHA, PFLUSHAN, PTESTR, PTESTW | Ordine e numero dei cicli di bus del walk |
| MOVES con SFC/DFC | Modo cache delle pagine (CM): letto e riportato in MMUSR, non applicato |
| Access fault formato 7, RTE, ripresa precisa in JIT e interprete | Errori fisici di bus (TEA): il PiStorm non li segnala oggi |
| Bit U e M, protezione W e S, bit G | MMU per la parte PowerPC |

CM non viene applicato perché mappare come non-cache una RAM che il kernel vede con cache crea alias incoerenti su ARM. Contano gli
attributi della mappa di Emu68, come oggi.

**Invarianti**, validi per ogni modifica:

1. Con MMU spenta il codice JIT generato è identico a quello attuale e il percorso caldo non ha controlli in più.
2. Ogni traduzione passa da un solo walker. Nessun altro file interpreta descrittori 68040.
3. L'handler ARM non provoca mai un secondo fault su memoria 68k: prima traduce, poi accede tramite indirizzo kernel o bus.
4. Una voce ombra non concede mai più di quanto conceda la tabella 68040 letta in quel momento.
5. Le tabelle ombra si possono buttare in ogni istante senza perdere correttezza.
6. Solo il core 0 vede le tabelle ombra. Gli altri core restano sulla mappa principale.

## 2. Architettura

```
indirizzo logico 68k
   ├─ dati:   MMU ARM ── tabelle ombra (utente / supervisore) ──► RAM
   │             └─ data abort ► walker ► voce ombra | bus PiStorm | access fault 68k
   └─ codice: cache di fetch software ► walker ► puntatore kernel alla pagina fisica
```

**Decisione: solo EL1, composizione in software.** La voce ombra contiene direttamente indirizzo logico → indirizzo reale. Il passaggio
fisico 68k → reale sta dietro una sola funzione, `m68k_phys_resolve()`.

| | Solo EL1 (scelto) | EL1 + stadio 2 |
|---|---|---|
| Rispetta EL2 riservato | sì | no |
| Costo di un miss TLB | un walk | walk annidato |
| Overlay, Zorro, ROM che cambiano | svuotamento delle ombre (raro) | invalidazione dello stadio 2 |
| Accessi al bus PiStorm | handler attuale, a EL1 | fault a EL2, handler da spostare |

Avevo liquidato troppo in fretta lo stadio 2: da solo non basta, ma unito alle tabelle ombra è un disegno valido. Se il manutentore
introduce EL2, cambia il contenuto di `m68k_phys_resolve()` (identità) e l'invalidazione; walker, fault e JIT restano uguali.

**Quando è attiva.** `mmu_active = TC.E || esiste un TTR abilitato con W=1`. Il manuale dice che i TTR valgono anche con TC.E=0; senza W
hanno solo effetto sulla cache, quindi non serve attivare nulla. Il passaggio attivo/inattivo cambia tabelle, svuota tutte le unità JIT e
cambia modo di generazione del codice.

## 3. Moduli e interfacce

| File nuovo | Contenuto |
|---|---|
| `include/emu68/m68k/mmu040.h` | Tipi e interfacce pubbliche |
| `src/M68k_MMU040.c` | Walker, TTR, PTEST. C puro |
| `src/aarch64/mmu_shadow.c` | Tabelle ombra, ASID, cambio spazio, invalidazione |
| `src/M68k_AccessFault.c` | Classificazione, frame formato 7, ripristino dello stato, doppio fault |
| `src/M68k_Fetch.c` | Traduzione e lettura del flusso istruzioni |

```c
typedef struct { uint32_t phys, status; uint8_t result; } mmu040_xlat_t;   /* OK, INVALID, WP, SUPER */

mmu040_xlat_t mmu040_translate(struct M68KState *, uint32_t va, unsigned flags); /* WRITE, SUPER, FETCH, PROBE */
bool  m68k_phys_resolve(uint32_t phys, struct m68k_target *);   /* RAM/ROM: puntatore e attributi; altrimenti bus */
void  shadow_install(uint32_t va, bool super, const mmu040_xlat_t *);
void  shadow_flush_page(uint32_t va, bool super, bool nonglobal_only);
void  shadow_flush_all(bool nonglobal_only);
void  shadow_switch(bool super);
void  m68k_set_sr(struct M68KState *, uint16_t sr);             /* scambio A7, spazio, maschera IRQ */
bool  m68k_push_frame(struct M68KState *, const void *, unsigned size);
const uint16_t *m68k_fetch_window(uint32_t va, bool super, unsigned *bytes_left);
```

`PROBE` traduce senza scrivere U/M e senza generare fault. Serve a debug, disassembler e sguardi in avanti del traduttore.

## 4. Walker 68040

- Prima i TTR (DTT per i dati, ITT per il fetch, il numero 0 vince), poi URP o SRP secondo il privilegio.
- Tre livelli 7/7/6 bit (5 con pagine 8K), descrittori indiretti compresi. W si accumula su tutti i livelli; S sta solo nella pagina.
- U viene scritto su ogni livello visitato, M solo su una scrittura permessa.
- Le tabelle si leggono dall'indirizzo **fisico** tramite `m68k_phys_resolve()`; se stanno in chip RAM passano dal bus.
- Gli operandi PC-relativi sono **dati**: usano DTT. Anche MOVES con codice 2 o 6 diventa accesso dati, sempre secondo il manuale.
- La lettura di TAS, CAS e CAS2 è trattata come scrittura: richiede il permesso di scrittura.

**Descrittori non validi.** Il manuale conferma quanto detto nella issue: il 68040 crea una voce ATC con R=0. Non la conserviamo: a ogni
accesso rifacciamo il walk. È più permissivo dell'hardware e corretto, perché una voce ATC può sparire in ogni momento. PTEST riporta
comunque R=0 in MMUSR.

| Istruzione/evento | Effetto |
|---|---|
| PFLUSH / PFLUSHN | Toglie la pagina nello spazio dato da DFC (due pagine ARM con 8K) |
| PFLUSHA / PFLUSHAN | Toglie tutto / tutto tranne le voci con G |
| PTESTR / PTESTW | Toglie la voce, rifà il walk aggiornando U/M, scrive MMUSR |
| Scrittura URP / SRP | Svuota lo spazio interessato se il valore cambia (sempre lecito) |
| Scrittura TC, TTR | Svuota tutto e ricalcola `mmu_active` |
| Reset | Azzera E in TC e nei TTR; P resta |

I bit riservati si leggono a zero. MOVEC, PFLUSH e PTEST in modo utente danno privilege violation (oggi il JIT non controlla per
PFLUSH/PTEST).

## 5. Tabelle ombra

**Spazi.** Due, utente e supervisore, ognuno con ASID proprio e voci nG. L'ASID 0 resta alla mappa principale.

**Alias.** Emu68 copre anche gli indirizzi che escono dai 32 bit: 4..8 GB in TTBR0 e -4..0 GB in TTBR1. Ogni spazio ha quindi due pagine L1
del core 0, una per TTBR0 e una per TTBR1, che puntano alle stesse L2. Le altre voci kernel sono copie di quelle principali;
`set_l1_entry()` le aggiorna anche nelle copie.

**Cambio di spazio**: TTBR0 vuota con ASID riservato → TTBR1 → TTBR0 nuova → ISB. Il passaggio intermedio evita che una lettura speculativa
crei voci con ASID sbagliato.

**Permessi.** Pagina scrivibile con M=0: sola lettura, il primo store fa rifare il walk e imposta M. Pagine S: assenti dallo spazio utente,
dato che il JIT gira a EL1. Mai eseguibili. Bit software per G.

**Pool.** Dedicato, 1024 pagine da 4K (4 MB) prese all'avvio. Se finisce si svuotano le ombre e si riparte; mai il ciclo infinito che oggi
segue l'esaurimento del pool principale. La dimensione va rivista con misure reali.

**TLB.** Invalidazioni solo locali (`VAE1`, `ASIDE1`), perché gli altri core non usano questi ASID. All'attivazione serve un `VMALLE1`
locale, per togliere le voci globali della mappa principale.

**Mappa principale che cambia** (overlay, Zorro, ROM, slow RAM): `mmu_map` e `mmu_unmap` sotto 4 GB alzano un contatore di generazione; il
core 0 svuota ombre, cache software e unità JIT prima di rientrare in codice 68k.

**Periferiche del Pi.** Il codice di Emu68 usa indirizzi bassi fissi (`0xf2......`), che con le ombre appartengono al 68k. Tutti gli accessi
interni del core 0 passano a una finestra nella metà kernel. I punti noti: `ps_protocol.c/.h`, `ps_classic_protocol.c`,
`ExecutionLoop.c` (`GetIPLLevel`), `support_rpi.c`, `start_rpi64.c`, file `bcm2712`. In debug, una mappa con la metà bassa vuota durante il
codice C li trova tutti.

## 6. Gestione di un data abort

1. Ricavare indirizzo a 32 bit, dimensione e verso dall'istruzione ARM, come già fa `vectors.c`. L'inizio dell'accesso si calcola dal
   registro base, non da FAR: con un accesso a cavallo di pagina FAR indica la seconda.
2. MMU inattiva: percorso attuale, invariato.
3. Tradurre ogni pagina toccata. Se una non è permessa: access fault 68k (sezione 7).
4. Destinazione RAM: installare la voce e ripetere l'istruzione ARM.
5. ROM in scrittura, chip set, I/O: emulare come oggi, ma con l'indirizzo **fisico**. A cavallo di pagina l'accesso si divide.
6. Se il fault nasce da codice di Emu68 e non da JIT, interprete o helper registrati: errore interno, con stampa e arresto.

Gli accessi al bus arrivano sempre qui, quindi la traduzione usa una piccola cache software a mappa diretta (256 voci), svuotata insieme
alle ombre.

## 7. Access fault e ripresa

È il cuore del lavoro. I fault si dividono in due classi, decise da una sola tabella per opcode comune a JIT e interprete.

| Classe | Quando | Stato visibile | PC nel frame |
|---|---|---|---|
| **Ripresa** | Letture; scritture di istruzioni con più store (MOVEM, MOVE16, MOVEP, CAS, CAS2, TAS, FMOVE.D/X/P, FMOVEM, FSAVE) | Come prima dell'istruzione | L'istruzione stessa |
| **Write-back** | Unico store finale dell'istruzione | Istruzione completata, store non eseguito | Istruzione successiva |

La seconda classe serve a programmi come Enforcer e MuForce: segnalano la scrittura vietata, la scartano e fanno RTE. Con la sola ripresa
(modello QEMU) la stessa istruzione rifarebbe il fault all'infinito. I sistemi operativi completano invece i write-back dal frame, come
richiede il manuale. Inoltre NEGX, ADDX, NBCD e rotazioni non hanno nulla da annullare, anche se cambiano X prima dello store.

### Frame formato 7 (60 byte, vettore 2)

- `SSW`: ATC=1; RW=1 in lettura; LK per TAS/CAS/CAS2; MA se manca la seconda pagina; SIZE, TT, TM secondo l'accesso.
- `FA`: primo byte dell'accesso, anche se il fault è sulla seconda pagina.
- Classe write-back: WB2S valido con WB2A e WB2D; WB1 e WB3 non validi. Il manuale (tabella 8-6, "Write Page Fault") mette in WB2 la scrittura che fallisce la
  traduzione, WinUAE usa WB3. Si segue il manuale; la scelta sta in un punto solo e va confermata con MuForce.
- Classe ripresa: nessun write-back valido e CM=0, perché MOVEM riparte da registri intatti.
- Fetch: TM 2 o 6, FA = indirizzo del prefetch, PC = istruzione che contiene la parola mancante.

**RTE** legge solo i primi 14 byte (0..$D), poi toglie 60 byte. CT, CU e CP riprendono l'eccezione in sospeso; CM riparte dall'istruzione.
Formato sconosciuto: format error, con il frame lasciato intatto.

**Scrittura dei frame.** `m68k_push_frame()` traduce tutto l'intervallo in scrittura prima di cambiare lo stato. Se fallisce: access fault
al posto dell'eccezione in corso. Se fallisce mentre si crea un access fault, o leggendo il suo vettore: doppio fault, CPU ferma fino al
reset, con messaggio nel log. Vale per tutte le eccezioni e gli interrupt.

### JIT

Con MMU attiva il traduttore controlla il codice ARM appena generato per ogni istruzione 68k. Se un registro 68k cambia prima
dell'ultimo accesso, l'istruzione viene rigenerata salvando prima quel registro (massimo quattro, in un registro SIMD libero). CC, FPSR e
FPCR vengono scritti prima di ogni istruzione che accede a memoria. Se la ripresa non è possibile, l'istruzione passa all'interprete.

RTE, STOP, scritture di SR, MOVES, MOVEC, PFLUSH, PTEST, CINV e CPUSH chiudono l'unità e passano all'interprete per una sola istruzione.

Dopo il codice dell'unità c'è una tabella con posizione ARM, istruzione 68k, registri salvati e FPIAR, una voce per istruzione.

L'unità si trova dall'indirizzo ARM cercando in avanti il marcatore della tabella, solo per un vero fault 68k.

**Ripresa nel JIT.** Il JIT non costruisce mai il frame. Su un fault 68k, o su un'eccezione, lo stato torna a inizio istruzione e
l'interprete riesegue quella sola istruzione: è lui a produrre fault, write-back e frame. Il single-step ARM non serve.
Gli eventuali accessi in lettura già fatti dall'istruzione vengono ripetuti, anche se diretti a un registro hardware.

**Helper.** `Load96bit` e `Store96bit` non vengono mai interrotti a metà: con MMU attiva il codice generato verifica prima tutto
l'intervallo di 12 byte, dal sito di chiamata. Vale anche per FMOVEM e per ogni altro helper che tocca memoria 68k.

### Interprete

Prima di ogni istruzione salva PC, SR e puntatore alla copia dei registri An, Dn e FP modificabili. Classe ripresa: ripristino e ritorno al
ciclo. Classe write-back: lo store è scartato e un nuovo byte `INTF.FAULT` (in `INT64` ce ne sono tre liberi) fa consegnare il fault prima
dell'istruzione seguente. Il controllo precede quello del trace, che oggi salta `ProcessIRQ`; con un trace in sospeso si imposta CT.

## 8. Fetch, traduttore e cache

- Ogni lettura del flusso istruzioni passa da `M68k_Fetch.c`: `cache_read_*(ICACHE)`, le circa 93 letture tramite `PC` nell'interprete,
  verifica e CRC delle unità, disassembler. Cache di fetch per pagina, separata per utente e supervisore.
- La cache software sotto i 16 MB usa come etichetta l'indirizzo fisico.
- Un'unità resta in una pagina 68k; può leggere la seguente solo per un'istruzione a cavallo. Vale anche per `M68K_GetSRMask` e
  `TryFollowBranch`, che si fermano davanti a una pagina non traducibile senza generare fault.
- Il fault di fetch nasce solo quando l'istruzione mancante è la prima da eseguire.
- Chiave dell'unità: indirizzo logico + S (bit 0, sempre libero). L'unità ricorda le pagine fisiche di origine; la verifica le confronta e
  usa le letture tradotte per fingerprint e CRC. La scorciatoia "ROM sempre valida" si applica all'indirizzo fisico.
- La concatenazione resta valida solo nella stessa epoca. Un cambio di S esce sempre dal JIT, quindi non serve controllare S nei salti.
- PFLUSH alza l'epoca **solo** se la pagina è stata usata per codice (bitmap per spazio). Altrimenti ogni page fault di Linux farebbe
  riverificare tutte le unità.
- CINV e CPUSH per linea e pagina prendono un indirizzo **fisico** (manuale 4.2): operano tramite alias kernel. Il comando proprio di Emu68
  per gli intervalli DMA mantiene l'indirizzo logico: va tradotto pagina per pagina.

## 9. Consigli della issue 274

Riguardano in gran parte il JIT PowerPC; ecco cosa ne resta per il 68040.

| Consiglio | Valutazione |
|---|---|
| Voce ATC con R=0 per descrittori non validi | **Confermato** dal manuale. Lo riporta PTEST; non lo conserviamo (sezione 4) |
| Mappa dei registri presa all'accesso, non a inizio istruzione | **Adottato**: un temporaneo può essere stato scaricato e riusato nel frattempo |
| Registrare anche i registri FP temporanei | **Adottato** |
| Snapshot differenziali, uno completo ogni 8 | **Non necessario**: i registri interi 68k sono fissi, un record completo è già di circa 8 byte |
| Indirizzo in un temporaneo, base aggiornata dopo l'accesso | **Adottato** come regola del modo MMU |
| `Store96bit`: GCC sposta X30/X4 e inverte gli store | **Adottato in altra forma**: verifica preventiva, helper mai interrotto |
| Confronto con esecuzione passo passo | **Non adottato**: niente test (sezione 11) |
| Non prendere QEMU come verità assoluta | **Adottato**: prevale il manuale, poi WinUAE, poi QEMU |
| Immagine NetBSD di Aminet | **Adottata** come prova di sistema |
| Bug PPC (`lwzux`, `stwux`, `putToLocalState`) | Fuori ambito |

## 10. Modifiche ai file esistenti

| File | Modifica |
|---|---|
| `src/aarch64/mmu.c`, `mmu.h` | Copie L1 del core 0, generazione della mappa, `m68k_phys_resolve()` |
| `src/aarch64/start.c` | Avvio |
| `src/aarch64/vectors.c` | Flusso della sezione 6, traduzione prima del bus |
| `src/ExecutionLoop.c` | `m68k_set_sr`, frame verificati, `INTF.FAULT`, esecuzione di una sola istruzione interpretata |
| `src/M68k_Translator.c`, `translation_unit.h` | Modo MMU, limite di pagina, chiave, record di ripresa, verifica, indice |
| `src/cache.c`, `src/M68k_SR.c` | Fetch tradotto, etichette fisiche, sguardi in avanti senza fault |
| `src/M68k_EA.c`, `M68k_MOVE.c`, `M68k_LINE0..F.c` | Ordine degli effetti e registrazione degli accessi |
| `src/M68k_Exception.c`, `M68k_ExceptionEntry.c` | Formato 7, frame verificati, cambio spazio |
| `src/M68k_Interpreter.cpp`, `M68k_INT_LINE*.cpp`, `interpreter.hpp` | Fetch, copia dello stato, RTE, MOVES, PFLUSH, PTEST, MOVEC, SR |
| `src/math/96bit.c` | Nessuna modifica al calcolo; verifica nel chiamante |
| `src/pistorm/*`, `src/raspi/*`, `src/bcm2712/*` | Finestra periferiche, reset della MMU |
| `include/emu68/m68k/state.h` | `INTF.FAULT`, dati del write-back in sospeso, stato della MMU |
| `docs/internals/ControlRegisters.md` | Registri MMU funzionanti |

Per non dimenticare siti, in modo MMU l'emissione di load/store verso memoria 68k passa da funzioni dedicate (`EMIT_M68kLoad`,
`EMIT_M68kStore`) che creano il record. Un controllo in debug scorre il codice ARM generato e segnala ogni accesso a memoria 68k senza
record.

## 11. Organizzazione del lavoro

È un unico intervento: TC.E resta bloccato finché tutte le parti non sono presenti, senza versioni parziali o codice provvisorio. Le
dipendenze danno solo l'ordine di scrittura.

| Blocco | Contenuto | Dipende da |
|---|---|---|
| A. Base | Repository git, toolchain, build di riferimento | - |
| B. Walker | `M68k_MMU040.c` | A |
| C. Memoria | Ombre, copie L1, finestra periferiche, generazione della mappa | A |
| D. Fault | Classi, frame, RTE, doppio fault, `m68k_set_sr` | B |
| E. Fetch | Fetch tradotto, chiavi, verifica, epoca | B |
| F. JIT | Controllo del codice generato, tabella di ripresa | C, D, E |
| G. Interprete | Copia dello stato, istruzioni MMU, MOVES | C, D, E |
| H. Integrazione | Sblocco di TC.E, reset, overlay, documentazione | tutti |

Il lavoro è svolto in sequenza da una sola persona o sessione.

### Verifica

Per decisione del proprietario del fork non si scrivono test e non si usano emulatori. Durante lo sviluppo si controlla solo che il codice
compili. Il comportamento si verifica su hardware reale: un Pi con PiStorm, con AmigaOS e `mmu.library`, MuForce, NetBSD e Linux m68k.

WinUAE è GPL ed Emu68 è MPL: si consulta il comportamento, non si copia codice.

## 12. Rischi

| Rischio | Contromisura |
|---|---|
| Accesso JIT senza record o con ordine sbagliato | Controllo del codice ARM generato; nel dubbio interprete |
| Costo di exception e RTE per cambio tabelle e uso dell'interprete | Misurare; se pesa, RTE formato 0 diretto nel JIT |
| Pagine di chip RAM molto usate passano sempre dall'handler | Cache software della sezione 6; è già così oggi per gli accessi emulati |
| Codice C del core 0 che tocca memoria bassa | Mappa di debug con metà bassa vuota |
| MuForce si aspetta WB3 o un PC diverso | Scelta in un punto solo, prova dedicata |
| Il progetto originale introduce EL2 o cambia il JIT | Confine unico in `m68k_phys_resolve()`, riallineamento frequente |
