# Contesto e Vincoli
Stiamo ottimizzando il client Windows per il controllo remoto di macOS.
**Vincolo architetturale rigido:** dobbiamo utilizzare esclusivamente l'accesso remoto nativo offerto da macOS (Screen Sharing / Apple Remote Desktop, basato su RFB/VNC ed estensioni proprietarie Apple), **senza installare alcun software host di terze parti sul Mac**.

L'obiettivo è massimizzare fluidità, reattività dell'input e leggibilità su **connessioni lente, instabili o ad alta latenza**.

# Tecniche allo Stato dell'Arte per Reti Lente
Di seguito le tecniche principali usate dai protocolli moderni più efficienti (come Fluid, Parsec, PCoIP, DeskRT) per operare bene con poca banda:

1. **Trasporto UDP invece di TCP (mitigazione dell'Head-of-Line Blocking):**
   Il TCP blocca l'intero flusso in attesa della ritrasmissione di un singolo pacchetto perso, causando freeze e accumulo di latenza. I protocolli moderni usano UDP (o WebRTC) per scartare i frame obsoleti e renderizzare subito lo stato più recente dello schermo.
2. **Codifica video hardware adattiva (H.264 / HEVC / AV1):**
   Trattare lo schermo come uno stream video a bitrate dinamico sfruttando l'accelerazione hardware. Quando la banda cala, si riducono fluidamente bitrate, qualità o framerate senza bloccare l'interazione.
3. **Compressione ibrida a regioni:**
   Distinguere tra aree statiche ad alto contrasto (come il testo, compresso in modo nitido/lossless o ad alta fedeltà) e aree in movimento (video, scrolling, animazioni, compresse in modo aggressivo/lossy), mantenendo i caratteri leggibili anche con pochissimi Mbps.
4. **Chroma Subsampling dinamico (es. 4:2:0) e riduzione della densità di pixel:**
   Dimezzare le informazioni di crominanza rispetto alla luminanza (4:2:0 invece di 4:4:4) e gestire in modo intelligente lo scaling dei display Retina (evitando di trasmettere pixel 2x inutili su reti lente) per tagliare drasticamente il peso dei frame.
5. **Ottimizzazione del flusso di controllo e dell'input:**
   Rendering del cursore lato client (per eliminare la sensazione di lag del mouse), pipelining adattivo delle richieste di aggiornamento (FramebufferUpdateRequest) e gestione del congestion control per evitare bufferbloat.

# Compito
Considerando il vincolo dell'host nativo di macOS (senza modifiche lato server), analizziamo insieme la fattibilità di queste tecniche:
1. Quali di queste tecniche possono essere effettivamente **negoziate o sfruttate** dal nostro client Windows dialogando con il server nativo di macOS (sia tramite RFB standard / encoding supportati da Apple, sia eventualmente tramite le estensioni proprietarie di macOS come il protocollo High Performance HEVC over UDP)?
2. Quali tecniche sono invece **impossibili lato client** perché richiederebbero un server custom sul Mac?
3. Quali **workaround o ottimizzazioni esclusivamente client-side** (es. negoziazione dinamica di pixel format/encoding, scaling, gestione buffer TCP, decodifica hardware) ci danno il miglior ritorno in termini di reattività su reti lente?

Parti con un'analisi tecnica sintetica punto per punto, così possiamo decidere su cosa concentrare lo sviluppo.

L'attuale implementazione del programma che parte dallo studio di Vesper https://github.com/Totaie/Vesper come hai documentato in PROTOCOL.MD la possiamo lasciare, lo studio riguarda l'implementazione di un alternativa.
