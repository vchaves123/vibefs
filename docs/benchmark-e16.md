# Comparação FFS e Vibe FS: build do Enlightenment 16 pelo pkgsrc

Teste de carga real da fase 1: compilar `wm/enlightenment16` e todas as suas
dependências (129 pacotes, inclusive `gcc14`, `python313`, `cmake`, `perl` e
`pulseaudio`) com o pkgsrc 2026Q3, uma vez num disco com o FFS do NetBSD e
outra num disco com o Vibe FS (módulo do kernel `vibefs.kmod`, mount nativo
no disco).

## Ambiente

- NetBSD 11.1 amd64, VM com 4 CPUs e 32 GB de RAM; discos virtio de 100 GB.
- FFS: `newfs -O 2` com os padrões, sem journal (sem WAPBL), em `ld1`.
- Vibe FS: `newfs_vibefs` com os padrões (bloco de 4 KiB, região de 1 GiB),
  em `ld2`. O formatador só aceita imagem; a imagem foi gravada no disco com
  `dd conv=sparse`.
- Os dois montados em `/build` com `noatime`, um de cada vez.
- `MAKE_JOBS=8` (o dobro das CPUs), para manter a fila de I/O cheia.
- No disco comum (o de boot) ficaram só os fontes (`DISTDIR`, 131 arquivos,
  419 MB, com checksum conferido), o tarball do pkgsrc e os pacotes
  produzidos. No disco de teste ficaram a árvore do pkgsrc extraída, o
  bootstrap, o prefixo, o banco de pacotes, o `WRKOBJDIR` e o `TMPDIR`.
- Os fontes foram lidos uma vez antes de cada rodada, para que o cache
  começasse igual.

## Resultado

| Fase | FFS | Vibe FS | Vibe FS / FFS |
|---|---|---|---|
| Extrair o pkgsrc (tar.gz) | 547 s | 343 s | 0,63 |
| Bootstrap | 308 s | 350 s | 1,14 |
| Build do e16 (tempo real) | 21 279 s (5 h 55) | 26 263 s (7 h 18) | 1,23 |
| Build: `user` | 49 698 s | 50 963 s | 1,03 |
| Build: `sys` | 8 898 s | 14 960 s | 1,68 |
| `umount` ao fim | 2,4 s | 10,2 s | |

Os dois terminaram sem erro, com os mesmos 129 pacotes e 327 989 e 327 995
arquivos no disco. O `vibefs_check` (via `vibefsdebug check`) não achou
problemas no disco do Vibe FS depois de desmontar.

## Os binários

Dos 24 291 arquivos dos pacotes, 4 738 diferem entre as duas rodadas; 70 dos
129 pacotes são idênticos byte a byte. As diferenças são as habituais de um
build sem `PKGSRC_MKREPRO` (que quebrava o build aqui, sem mensagem):

- 4 579 arquivos `.pyc`: 3 bytes do cabeçalho, a data do fonte;
- 76 bibliotecas `.a` (data gravada pelo `ar`) e 62 páginas de manual;
- 13 executáveis e bibliotecas: por exemplo, o `libjpeg` difere em 1 byte, a
  data do build (`build 20261216` contra `20261217`).

Nada indica dado corrompido.

## Microbenchmark

Medido depois, nos mesmos discos, com os mesmos sistemas de arquivos
formatados de novo (`dd` com blocos de 1 MiB, cache frio depois de
desmontar e montar).

| Teste | FFS | Vibe FS | Vibe FS / FFS |
|---|---|---|---|
| Escrever 4 GiB e `sync` | 73,7 s | 191,4 s | 2,6 |
| Ler 4 GiB, cache frio | 35,7 s | 454,1 s | 12,7 |
| Ler 4 GiB, cache quente | 4,1 s | 5,2 s | 1,3 |
| `cp` de 4 GiB no mesmo sistema e `sync` | 115,4 s | 1040,7 s | 9,0 |
| Criar 20 000 arquivos de 8 KiB | 99,8 s | 107,0 s | 1,07 |
| `find` e `ls -l` dos 20 000, frio | 1,0 s | 4,2 s | 4,2 |
| `rm -rf` dos 20 000 | 20,4 s | 23,9 s | 1,17 |
| `rm` de 8 GiB | 1,06 s | 0,24 s | 0,23 |

## Leitura dos números

- Criar e apagar muitos arquivos pequenos, e a metadata em geral, está no
  mesmo nível do FFS (a extração do pkgsrc foi até mais rápida).
- O ponto fraco é a E/S sequencial de arquivos grandes: a leitura a frio é
  12 vezes mais lenta (9 MB/s) e a escrita 2,6 vezes. A especificação manda
  os dados direto ao disco em blocos de 4 KiB, sem leitura antecipada nem
  junção de pedidos; um disco virtio paga cada pedido. Isso explica o `sys`
  maior do build e a espera de I/O na instalação dos binários grandes do
  `gcc14` (vários minutos de `biowait`).
- Com o cache quente a leitura é quase igual, então o custo não é da camada
  de nomes nem do núcleo, e sim do caminho até o disco.

## Limites do teste

- Uma rodada de cada, em discos diferentes (`ld1` e `ld2`, do mesmo tipo).
  Não se separou o efeito do disco do efeito do sistema de arquivos.
- Os 32 GB de RAM guardam muita escrita em cache; um disco ou uma memória
  menores aumentariam o peso do I/O.
- O build é em boa parte limitado por CPU (`user` quase igual nos dois).

## O que o teste achou

- `bind(2)` de um socket Unix criava um arquivo comum em vez de um socket:
  o Python (`multiprocessing`) falhou ao empacotar. Corrigido em `aec3dce`,
  com um caso de teste novo (`sock`).
- O formatador só aceitava imagem; passou a formatar disco real (fração de segundo, em vez de 6 a 7 minutos com a imagem esparsa e `dd`).
- A E/S sequencial de arquivos grandes é o ponto a melhorar (leitura
  antecipada e pedidos maiores).

## Otimização da E/S de arquivo grande e cache de leitura (NetBSD)

Depois do benchmark acima, a E/S sequencial de arquivo grande foi corrigida em duas etapas (commit `acb0ab8` e o seguinte). Causas: o núcleo fazia um pedido ao disco por bloco de 4 KiB, e o `vn_rdwr` no dispositivo de bloco passava pelo buffer cache, que corta em 2 KiB. Agora blocos seguidos vão num pedido só, o módulo usa buffers de `MAXPHYS` direto no disco, e `read(2)` passa pelo cache de páginas (`ubc_uiomove`), com as páginas que faltam lidas em corridas.

Microbenchmark, mesmo disco (FFS / Vibe FS antes / Vibe FS depois):

| Teste | FFS | Antes | Depois |
|---|---|---|---|
| Escrever 4 GiB + sync | 74 s | 191 s | 78 s |
| Ler 4 GiB frio | 36 s | 454 s | 39 s |
| Ler 4 GiB quente | 4,1 s | 5,2 s | 4,2 s |
| `cp` 4 GiB + sync | 115 s | 1041 s | 107 s |

Build de `devel/cmake` (extrair, bootstrap, compilar; FFS / Vibe FS sem cache de leitura / com cache): 3079 s / 4252 s / 4036 s. O cache ajudou pouco no build: o tempo extra está em `sys` (metadados, arquivos pequenos, `exec`), não na releitura de dados. Desempenho fica para depois da fase 2 (o journal pode mudar estes caminhos).

## Segunda rodada: os dois com journal (18 e 19/12/2026)

Mesma máquina, mesmos discos, mesmo pkgsrc e `MAKE_JOBS=8`. FFS com WAPBL
(`mount -o log,noatime`) em `ld1`; Vibe FS com journal (`newfs_vibefs -M`,
102,4 MiB) em `ld2`. O código do Vibe FS é o da fase 2, portanto a diferença
para a primeira rodada não vem só do journal.

| Fase | FFS sem journal | FFS com journal | Vibe FS sem journal | Vibe FS com journal | Vibe / FFS (com journal) |
|---|---|---|---|---|---|
| Extrair o pkgsrc | 547 s | 190 s | 343 s | 360 s | 1,89 |
| Bootstrap | 308 s | 285 s | 350 s | 412 s | 1,44 |
| Build do e16 (tempo real) | 21 279 s (5 h 55) | 20 940 s (5 h 49) | 26 263 s (7 h 18) | 27 659 s (7 h 41) | **1,32** |
| Build: `user` | 49 698 s | 50 204 s | 50 963 s | 51 598 s | 1,03 |
| Build: `sys` | 8 898 s | 9 293 s | 14 960 s | 14 892 s | 1,60 |
| `umount` | 2,4 s | 2,7 s | 10,2 s | 10,4 s | |

A distância no build passou de 23% para 32%: o FFS ficou 1,6% mais rápido e o
Vibe FS 5,3% mais lento. O `sys` do Vibe FS não mudou, então o tempo a mais é
de espera; onde se espera não foi medido.

### Integridade

Os dois builds terminaram sem erro, com 129 pacotes. No disco do Vibe FS,
`vibefsdebug check` achou 0 problemas e `fsck_vibefs -n` respondeu `clean`.

Os 24 291 arquivos dos pacotes têm os mesmos caminhos nos dois. 72 pacotes são
idênticos e 5 257 arquivos diferem. Entre duas compilações no próprio FFS
diferem 5 266.

- 4 579 `.pyc`: 4 577 só no cabeçalho (data do fonte); 2 (`test_text`) mudam 15
  bytes de tamanho, o que também acontece entre as duas rodadas do FFS.
- 590 páginas de manual e `info`: datas.
- 76 bibliotecas `.a`: 74 só no cabeçalho do `ar`; 2 têm a hora do build.
- `cc1*`, `libperl.so` e `libpython3.13.so`: de 5 a 16 bytes, que diferem na
  mesma posição e quantidade entre duas compilações no FFS.
- `libgdbm`, `config.h`, `Config_heavy.pl`, `perlbug` e `perlthanks`: data do build.
- `libgettextlib-1.0.so`: ver abaixo.

Tipo, modo, dono, caminho e destino de link das 26 798 entradas dos pacotes são
iguais, menos o modo dos links simbólicos.

### Diferenças de comportamento entre os sistemas de arquivos

- **`utimes`.** O `configure` do gettext responde `no` a "whether the utimes
  function works" no FFS e `yes` no Vibe FS, e por isso a `libgettextlib` usa
  funções diferentes. O programa do teste, rodado nos dois (com e sem WAPBL,
  `noatime`): num arquivo recém-criado, o FFS devolve a hora atual no `atime`
  logo depois de `utimes`; o Vibe FS devolve o valor gravado, como o POSIX pede.
- **Modo de link simbólico (corrigido depois desta rodada).** O FFS cria os
  links com `rwxr-xr-x` (`0777` menos a `umask`) e o Vibe FS criava com
  `rwxrwxrwx`, nos 1 445 links dos pacotes: o núcleo gravava `0777` fixo e o
  módulo do NetBSD ignorava o modo recebido. Agora o módulo passa o modo
  (`vibefs_vfs_symlink_mode`); o FUSE continua com `0777`, o normal no Linux.

## Terceira rodada: só o Vibe FS, com gravação por trás (23/12/2026)

Mesmos discos, mesmo pkgsrc e `MAKE_JOBS=8`, só o Vibe FS com journal em
`ld2`; o FFS é o da segunda rodada. **A máquina passou a ter 16 GB de RAM**
(32 GB nas rodadas anteriores), então a comparação não é exata. O código
inclui o furo com TRIM, o congelamento, a gravação por trás, o CIO e o
equilíbrio entre discos.

| Fase | FFS com journal | Vibe FS antes | Vibe FS agora | Agora / FFS |
|---|---|---|---|---|
| Extrair o pkgsrc | 190 s | 360 s | 326 s | 1,72 |
| Bootstrap | 285 s | 412 s | 327 s | 1,15 |
| Build do e16 (tempo real) | 20 940 s (5 h 49) | 27 659 s (7 h 41) | 23 777 s (6 h 36) | **1,14** |
| Build: `user` | 50 204 s | 51 598 s | 51 199 s | 1,02 |
| Build: `sys` | 9 293 s | 14 892 s | 14 430 s | 1,55 |
| `umount` | 2,7 s | 10,4 s | 10,8 s | |

O `sys` quase não mudou; o ganho no build é de menos espera. A causa não foi
isolada.

### Integridade

129 pacotes, `vibefsdebug check` com 0 problemas, `fsck_vibefs -n` `clean`.
A instalação do `gcc14` fez 3 compilações, o normal. Tipo, modo, dono,
caminho e destino de link das 25 763 entradas dos pacotes são iguais aos do
FFS, inclusive o modo dos links simbólicos.

70 pacotes são idênticos aos do FFS e 5 289 arquivos diferem: os mesmos tipos
da segunda rodada (`.pyc`, `.a`, manuais e `info`, binários com a hora do
build) e mais:

- `libjpeg-turbo`, `nasm` e `speex`: os binários têm a data da compilação
  (`20261223` contra `20261219`).
- A documentação HTML do `nasm` saiu sem o número da versão. É uma corrida do
  `Makefile` do próprio `nasm` em build paralelo: o alvo `html` chama outro
  `make`, e os dois geram `version.src` ao mesmo tempo. O log mostra a geração
  dupla também no FFS; nesta rodada o HTML foi montado enquanto o arquivo era
  reescrito.

### O que as rodadas acharam

A rodada anterior a esta (não usada na tabela) achou um defeito: a gravação
por trás mudava `mtime` e `ctime` na hora de gravar, e o `make` recompilava
545 arquivos na instalação do `gcc14`. Corrigido antes desta rodada.
