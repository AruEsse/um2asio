# UM2 ASIO (WinUSB)
n*[English version](README.md) · Licenza [MIT](LICENSE)*

Driver ASIO in user mode per Behringer UM2 (TI PCM2902, VID 08BB PID 2902). Usa WinUSB
(incluso in Windows) e i trasferimenti isocroni WinUSB, quindi non serve nessun driver
kernel di terze parti e niente modalità test-signing.

## Differenze rispetto al driver Ploytec 2.8.40

| | Ploytec 2.8.40 (rapid) | UM2 ASIO |
|---|---|---|
| Pacchetti in ingresso in coda sul bus | 3–4 ms | 16 ms (regolabile, **non aggiunge latenza**) |
| Margine in uscita | fisso, legato alla modalità | regolabile (4 ms predefinito, provato 10 minuti senza dropout) |
| Pianificazione USB | frame espliciti, risincronizzazione a +4 | ASAP con stream continuo, recupero automatico |
| Thread audio | priorità 31 forzata dal kernel | MMCSS "Pro Audio", priorità critica |
| Buffer ASIO | legato alla modalità (48/128/256…) | qualunque multiplo di 16 campioni |
| Diagnostica | solo DbgPrint | contatori nel pannello + log |

Con buffer 48 e margine 4 ms (predefinito) la latenza è 2 ms in ingresso e 5 ms in uscita,
più circa 1 ms di conversione AD/DA.

## Limiti

- Solo ASIO: con WinUSB la UM2 non compare più come scheda audio di Windows.
- Un solo programma alla volta.
- Solo 48 kHz per ora: l'impostazione di registrazione usata supporta solo 48 kHz
  (per 44,1 kHz bisognerà selezionarne un'altra).

## Installazione

1. Compila con `build.bat`, oppure usa i file già presenti in `bin\`.
2. **Associa WinUSB alla UM2 con [Zadig](https://zadig.akeo.ie/):**
   - Options → *List All Devices*, poi togli la spunta a *Ignore Hubs or Composite Parents*.
   - Scegli **USB Audio CODEC (Composite Parent)**, cioè la riga con USB ID `08BB 2902` *senza* "Interface".
   - Driver di destinazione **WinUSB** → *Replace Driver* (oppure *Install Driver*).
3. Verifica: `bin\um2test.exe --info` deve stampare i descrittori di riproduzione e registrazione.
4. Registra il driver ASIO da una PowerShell **come amministratore**:
   ```powershell
   .\install.ps1
   ```
5. Nella DAW scegli **UM2 ASIO**.

## Sequenza di test completa

Dopo Zadig, da una PowerShell normale (non serve amministratore) nella cartella `um2asio`:

```powershell
powershell -ExecutionPolicy Bypass -File .\test-um2.ps1
```

Il test dura circa 13 minuti e verifica, in ordine:
- il driver in uso
- i descrittori
- 30 secondi con impostazioni larghe
- **10 minuti a buffer 48 e margine 2 ms**
- 60 secondi attraverso il driver ASIO, con l'ingresso mandato in uscita (puoi ascoltare la chitarra)

Aggiungi `-Loopback` se colleghi un cavo da un'uscita a un ingresso, per misurare la latenza
reale. I risultati e il log finiscono in `results\<data>\`.

## Test senza DAW

```powershell
& "C:\Program Files\UM2ASIO\um2test.exe" --seconds 600 --buffer 48 --safety 2
```

Ogni 5 secondi stampa i contatori: `in err`/`resync` (ingresso) e `out drop` (uscita).
Con `--loopback` e un cavo da un'uscita a un ingresso misura anche la latenza
andata-e-ritorno reale.

## Pannello di controllo

Si apre dal pulsante "ASIO settings" della DAW.

![Pannello di controllo](docs/panel.png)

Contiene:
- **ASIO buffer size**
- **Output safety margin**: abbassalo per ridurre la latenza in uscita, alzalo se senti dropout.
- **Input USB queue**
- Contatori in tempo reale.

Le impostazioni sono salvate in `HKCU\Software\UM2ASIO`. Gli eventi anomali vengono scritti
in `%LOCALAPPDATA%\UM2ASIO\um2asio.log`.

## Tornare al driver Ploytec o a quello di Windows

Gestione dispositivi → la UM2 (sotto "Dispositivi Universal Serial Bus") → *Disinstalla
dispositivo*, con la spunta su *Tenta di rimuovere il driver*. Poi ricollega la UM2: Windows
userà di nuovo il driver associato in precedenza. Se serve, reinstalla il driver Ploytec.
Per rimuovere il driver ASIO: `.\install.ps1 -Uninstall`.

## Risultati dei test

Su PC con controller AMD xHCI USB 3.1, buffer 48 campioni, 10 minuti ciascuno:

| Margine in uscita | Errori in ingresso | Dropout in uscita | Log |
|---|---|---|---|
| 3 ms | 0 | 1 | [stress-600s-3ms.txt](docs/tests/stress-600s-3ms.txt) |
| 4 ms | 0 | 0 | [stress-600s-4ms.txt](docs/tests/stress-600s-4ms.txt) |

## Come è nato

Analizzando il driver Ploytec 2.8.40 (`busb2902.sys`) è emerso che nelle modalità a 1 ms
("highspeed", "rapid") tiene in coda solo 3–4 trasferimenti isocroni con frame espliciti.
Con lo stack xHCI di Microsoft, un picco di latenza DPC di qualche millisecondo gli fa perdere
la sincronizzazione: dopo circa 2 minuti compaiono gracchi. Questo driver separa la coda in
ingresso, che è lunga e non aggiunge latenza, dal margine in uscita, che è regolabile.
