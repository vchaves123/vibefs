# Compilação do Python: FFS e Vibe FS com blocos de 16 KiB

Medido em 25/12/2026 no NetBSD 11.1 amd64 (máquina virtual, discos virtio de 100 GB).

## Como foi medido

- Carga: descompactar o pkgsrc, fazer o bootstrap e compilar `lang/python313` com as dependências (12 pacotes), `MAKE_JOBS=8`.
- FFS: FFSv2, blocos de 16 KiB com fragmentos de 2 KiB, `-o log,noatime` (journal WAPBL).
- Vibe FS: blocos de dados de 16 KiB, journal, `noatime`.
- Duas rodadas de cada: uma **limpa** (vale para os tempos) e uma **com DTrace** (vale para explicar). Na rodada com DTrace nenhum registro foi perdido.

Limites:

- É **uma rodada de cada**. Diferenças pequenas podem ser ruído.
- O FFS rodou num disco virtual (`ld1`) e o Vibe FS em outro (`ld2`). Não foi feita a rodada com os discos trocados.
- As amostras de processador vêm da rodada com DTrace, que é mais lenta que a limpa. Os segundos por função são aproximados.

## Resultado

| Etapa | FFS | Vibe FS | Vibe / FFS |
|---|---|---|---|
| Descompactar o pkgsrc | 182,6 s | 227,5 s | 1,25 |
| Bootstrap | 289,2 s | 309,8 s | 1,07 |
| Compilar o Python | 795,0 s | 868,6 s | 1,09 |
| `sync` | 1,5 s | 0,4 s | - |
| Desmontar | 2,5 s | 9,6 s | 3,8 |
| Espaço ocupado (`df`) | 1.317.546 KiB | 2.595.616 KiB | 1,97 |

A verificação de integridade está na seção seguinte.

## Integridade

Conferida depois, nos discos deixados pela última rodada (a com DTrace), com o sistema montado de novo, somente para leitura.

| Verificação | FFS | Vibe FS |
|---|---|---|
| Estrutura (`fsck_ffs -fn`, `fsck_vibefs -n`) | sem erros | sem erros |
| Arquivos dos pacotes instalados (`pkg_admin check`, 6.596 arquivos de 18 pacotes) | sem erros | sem erros |
| Árvore do pkgsrc (234.925 arquivos, SHA-256) | igual à do Vibe FS | igual à do FFS |

- A árvore do pkgsrc dos dois é igual byte a byte, e tem os mesmos nomes do pacote original. Faltam só 5 arquivos da pasta `distfiles`, que o script troca por um link. O conteúdo não foi comparado direto com o pacote.
- No fim das rodadas, o script chamava o `fsck_ffs -n`, que no FFS com journal só responde que o sistema está limpo e não verifica nada. Por isso a verificação do FFS foi refeita com `-f`.
- O Vibe FS tem checksum nos metadados, **não no conteúdo dos arquivos**: um dado trocado pelo disco não seria percebido por ele nem pelo `fsck`.
- Isto não testa queda de energia nem disco com defeito.

## Onde está o tempo

### Descompactar (+45 s): é processador, não disco

O `tar` é um processo só, então esta é a comparação mais limpa. O Vibe FS gasta **67 s a mais de processador dentro do kernel** e passa **22 s a menos esperando**. O disco não é o que o atrasa.

| Para onde vai o processador a mais | Cerca de | Onde no código |
|---|---|---|
| Procurar blocos livres no mapa de bits, durante o `write` | 36 s | `scan_range`, `core/vibefs_alloc.c` |
| Criar o inode: recodificar o bloco do mapa de inodes (duas cópias) | 9 s | `vibefs_imap_encode`, `map_write` |
| Criar o inode: percorrer a tabela de inodes em memória | 8 s | `vibefs_ic_create`, `core/vibefs_inode.c` |
| Alocar e liberar áreas temporárias grandes nas árvores B | 4 s ou mais | `core/vibefs_btwrite.c` |

- **Busca de espaço livre.** Mais da metade do tempo de `scan_range` está em `vibefs_le64_get` (`core/vibefs_endian.h`), que monta um número de 64 bits byte a byte em vez de ler de uma vez. Há também uma suspeita não medida: a busca por um trecho do tamanho pedido pode varrer a região inteira duas vezes.
- **Tabela de inodes.** Ela tem 1024 posições fixas (`IC_BUCKETS`). Com cerca de 300 mil arquivos, cada posição vira uma fila longa. O tamanho das filas não foi medido.
- O Vibe FS também lê o relógio duas vezes ao mudar atributos, e o FFS uma. No total da etapa a diferença de relógio é de uns 4 s.

### Bootstrap (+21 s) e compilação (+74 s)

Na compilação o Vibe FS usa 72 s a mais de processador (62 s no kernel). Com 8 processos em paralelo, não dá para dividir o tempo de parede entre processador e espera: as esperas se sobrepõem.

- **Processador:** a mesma busca de espaço livre (cerca de 18 s), o mapa de inodes e a tabela de inodes (cerca de 7 s), áreas temporárias (cerca de 4 s). O `unlink` custa 17 s a mais, e a maior parte disso **não foi explicada** por estes dados.
- **Arquivo pequeno que cresce.** Arquivos de até 320 bytes ficam dentro do inode. Quando um deles cresce, o Vibe FS grava o bloco novo na hora, em quatro gravações de 4 KiB, esperando cada uma. O FFS não tem esse passo. Somando todos os processos: 9,4 s de espera.
- **Leitura de volta.** O Vibe FS faz 3.078 leituras de disco na compilação e o FFS 38. A explicação provável é que o bloco gravado no passo acima é lido de volta logo em seguida. Somando os processos: 11 s. A causa não foi provada.

### Desmontar (+7 s)

Quase tudo (cerca de 6 s) é percorrer a mesma fila longa da tabela de inodes em memória, ao tirar cada inode dela.

## Disco

| Rodada limpa, execução inteira | FFS | Vibe FS |
|---|---|---|
| Operações de disco | 458 mil | 447 mil |
| Dados transferidos | 2,5 GiB | 4,1 GiB |
| Tempo com o disco ocupado | 123 s | 107 s |

- O Vibe FS grava **1,6 vez** mais dados, com o mesmo número de operações, e ainda ocupa menos tempo de disco no total (na compilação ocupa mais: 36 s contra 23 s).
- **Tamanho das gravações ao descompactar:** no FFS a maioria é de 2 KiB (335 mil de 379 mil). O Vibe FS grava blocos maiores e mais em sequência (87% contra 73%).
- **Zeros.** Um arquivo pequeno ocupa um bloco de 16 KiB inteiro, e o resto é gravado com zeros. Estimativa: 1,15 GiB de zeros ao descompactar.
- **Metadados duas vezes.** O Vibe FS grava os metadados no journal e depois no lugar, este último um bloco de 4 KiB por vez, esperando cada um.
- **Descargas de cache do disco:** 5 a 7 vezes mais no Vibe FS (1.224 contra 184 na compilação). Somam 2,5 s nessa etapa.

## Espaço: o dobro vem do bloco de 16 KiB

| Componente | FFS | Vibe FS | Diferença |
|---|---|---|---|
| Dados dos arquivos | 1.138.506 KiB | 2.322.116 KiB | +1.183.610 |
| Inodes contados no `df` | 0 | 156.864 KiB | +156.864 |
| Journal | 65.584 KiB | 104.852 KiB | +39.268 |
| Outros metadados | 0 | 4.756 KiB | +4.756 |
| Diretórios | 113.504 KiB | 7.188 KiB | -106.316 |

- **93% da diferença** está nos dados: o FFS guarda o fim de um arquivo em pedaços de 2 KiB; o Vibe FS usa o bloco de 16 KiB inteiro. Só os 90 mil arquivos entre 321 e 2.048 bytes ocupam 1,4 GiB no Vibe FS e 176 MiB no FFS.
- Os arquivos guardados dentro do inode (136 mil) economizam 264 MiB em relação ao FFS.
- A linha dos inodes é em parte contabilidade: o FFS reserva os inodes fora do total do `df`.
- **Estimativa, não medida:** com blocos de 4 KiB o Vibe FS ocuparia quase o mesmo que este FFS.

## Candidatos a melhoria (nenhum feito)

Em ordem do ganho esperado:

1. Busca de espaço livre: ler 64 bits de uma vez e não varrer a região duas vezes.
2. Tabela de inodes em memória com tamanho proporcional à máquina.
3. Não recodificar o bloco inteiro do mapa de inodes a cada inode.
4. Reaproveitar as áreas temporárias das árvores B.
5. Não gravar na hora, nem ler de volta, o arquivo que sai do inode.
6. Fragmentos ou final de arquivo compartilhado, para o espaço. Muda o formato.

A investigar: o custo do `unlink` na compilação.
