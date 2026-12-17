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
