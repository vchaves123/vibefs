# tests/

Testes do núcleo e das ferramentas, contra arquivos de imagem. Todos rodam
com `make test`, no build normal e no build com AddressSanitizer e
UndefinedBehaviorSanitizer.

| Teste | O que confere |
| --- | --- |
| `test_platform`, `test_format` | Plataforma e layout de cada estrutura do disco |
| `test_crc`, `test_siphash`, `test_uuid` | Funções de base contra vetores conhecidos |
| `test_os_user` | Camada de SO de espaço de usuário |
| `test_mkfs` | Criação do sistema de arquivos: layouts, recusas e danos |
| `test_check` | Conferência completa: sem problemas em sistemas íntegros, o problema certo para cada dano, dano aleatório com semente fixa |
| `test_btree` | Gravação na árvore B+ contra um modelo em memória, com semente fixa: casos de borda, raiz no inode e em bloco, altura máxima, falta de espaço, rebalanceamento; cada estado conferido pelo percurso completo, sem vazamento de blocos |
| `test_cache` | Cache de metadados: versões e checksums na ida ao disco, slots de inode isolados, blocos danificados recusados, despejo, erros de escrita, thread de gravação, árvore B+ sobre o cache, várias threads |
| `test_mount` | Montagem e desmontagem: rótulos sujos e limpos em todos os discos e nas duas cópias, batimento, montagem dupla, queda, `-f`, só leitura sem nenhuma escrita, bits de recurso, discos faltando, falhas de escrita |
| `test_inode` | Inodes em memória e dados do arquivo: atributos e erros de `get`, inline (320/321 bytes) e volta, extents no inode, árvore (14º extent, nível interno, volta com até 10), junção de extents, buracos, `fallocate` e extents não escritos com bloco de dados de 4 e de 64 KiB, resto do bloco zerado ao diminuir e aumentar, apagar com última referência, lista de órfãos (queda e nova montagem, truncamento interrompido, registros errados descartados, centenas de registros), falta de espaço (inclusive a conversão para árvore desfeita), erros de E/S (escrita, leitura, inode que não grava e `flush` depois), dano que o `vibefs_check` precisa achar (e o que não deve acusar), modelo aleatório com arquivo em memória conferido no disco, várias threads, a trava do arquivo (truncar e `fallocate` esperam uma leitura em andamento, com leitura e escrita do disco retardadas de propósito), criar e apagar o mesmo inode contra threads que o pedem (inclusive com a geração), limites exatos do que `ic_validate` aceita, resto do bloco de 64 KiB zerado, leitura parcial seguida de erro, criação com cada leitura e escrita do disco falhando, montagem só de leitura sem apagar nem gravar um inode sem links e mensagem exata de cada dano do `vibefs_check` |
| `test_dir` | Diretórios: raiz do `mkfs`, nomes (1 a 255 bytes, recusas), todos os tipos, inline e árvore com conversão nos dois sentidos, colisões de hash (hash trocado por função de teste, sequência cheia), `readdir` com cookies estáveis e retomada, `rename` (mesmo diretório, entre diretórios, com substituição, ciclos, regras do POSIX, formatos e colisões), `unlink`/`rmdir` com arquivo aberto, queda e recuperação de órfãos, só leitura, `EMLINK`, falta de espaço e erros de E/S (cada leitura e escrita da operação falhando uma vez, tudo desfeito e conferido pelo `vibefs_check`), dano que o `vibefs_check` precisa achar, modelo aleatório contra oráculo com cinco sementes e quatro funções de hash, e várias threads. `VIBEFS_TEST_VERBOSE=1` mostra a cobertura do modelo |
| `test_alloc` | Alocador: liberação adiada até o `sync` (e na hora para bloco recém-alocado), alinhamento de dados e preenchimento de blocos de dados já usados, troca de região, falta de espaço, grupos de inodes criados e devolvidos, gerações em lotes, depois de queda e acima de 32 bits, resumo refeito depois de queda, cabeçalho corrigido pelo mapa de bits, bloco danificado do resumo refeito, montagem forçada que falha deixando os rótulos sujos, versão que não volta com cópia antiga, busca que dá a volta sem partir um trecho, grupo e folha da árvore de inodes que ficam perdidos quando o cabeçalho não pode ser gravado (e rótulos sujos na desmontagem), região com a árvore de grupos danificada deixada de lado (na montagem e no uso), árvore ilegível só por ora que não tira a região de uso, desfazer de uma mudança da árvore que segue a raiz nova, trecho curto na região do alvo, região sem contadores lida no uso, cabeçalho de região corrigido na montagem forçada, erro de leitura numa região que passa para a seguinte, cabeçalho ilegível depois de queda lido no `sync`, bloco do resumo com campo errado refeito, empate de regiões, limite de blocos livres para criar um grupo, modelo aleatório conferido no disco e com `vibefs_check`, várias threads |
| `test_vfs` | Camada de operações: cada operação com os erros e a ordem das verificações, permissões (dono, grupo, grupos suplementares, superusuário), sticky, flags imutável e só-acréscimo, setuid e setgid, regras de `setattr`, arquivos abertos e apagados abertos, acréscimos, limites, identificadores NFS, `statvfs`, `relatime`, estado só leitura de um disco que sai (R30) e `ENXIO`/`ENODEV` virando `EIO`; `vibefs_check` em cada imagem que sobra |
| `test_model` | Modelo da camada de operações: oráculo POSIX em memória comparado operação a operação (resultados e erros) com sequências aleatórias de várias sementes, desmontagem e montagem no meio com `vibefs_check`; falha de escrita no dispositivo (só leitura, `EROFS`, estado confirmado intacto), disco cheio (`ENOSPC`) e threads sobre nomes, dados e acréscimos |
| `test_crit` | Cópia dupla dos metadados críticos da região 0 (R31), em imagens de uma região, de várias regiões num disco e de dois e três discos, com blocos de dados de 4 e 64 KiB: onde o `newfs` põe a cópia, cada bloco crítico e cada cópia danificados (byte trocado, zerado, ilegível) com leitura, `vibefs_check`, montagem só leitura sem escrita e montagem de gravação que repara, as duas cópias ruins, bloco de inodes julgado inode por inode, versão maior vence e o original no empate, queda entre as duas gravações e cópia rasgada em cada ponto, reparo que não toca na única cópia boa, ordem de escritas e flushes entre discos, cópias iguais depois de uma carga de verdade e de uma queda, disco faltando (o da região 0, o da cópia, os dois), superbloco que aponta a cópia para lugar errado |
| `test_remount` | Troca de modo (`vibefs_vfs_remount`): ciclo leitura e escrita, só leitura, leitura e escrita com dados antes e depois e conferência por `vibefs_check` a cada passo; rótulos limpos e nenhuma escrita em disco em só leitura (com a thread de gravação e o batimento ligados); `EROFS` em toda operação que muda; recusas (falha de execução, degradada, suja, congelada, `ro_compat`, rótulos mudados); arquivos abertos e apagados-abertos atravessando as trocas; disco que para em cada escrita da troca, nos dois sentidos (sem perda e sem rótulo limpo com alocador ligado); operação dentro da porta quando a troca pede; toda operação da camada esperando a troca (uma a uma, com disco lento), desmontagem forçada e segunda troca que não passam pela porta; erro de escrita passageiro e falha de criação da thread em cada passo da troca (rótulos, alocador, cache como estavam); cada campo dos rótulos mudado sob a montagem só leitura (inclusive pelo rótulo de reserva); recontagem de livres, recolhimento de órfãos e lote de gerações na troca para leitura e escrita; várias threads escrevendo enquanto outra alterna o modo |
| `test_subvol_ro` | Sistema que teve subvolumes (bit `SUBVOL`, segundo subvolume povoado, montado à mão com as camadas de baixo): monta só como somente leitura, `fsck`, `grow`, `remove`, `journal` e `recreate` recusam sem escrever nada (também com transação pendente no journal), `vibefs_check` não aponta nada |
| `test_fnode` | Tabela de nós do driver FUSE (sem libfuse): ids e contagens de `lookup`, links, `forget`, arquivo apagado que vive até o último `forget`, destruir com nós retidos, gancho de exportação (o inode pedido por handle não fica na tabela, `vget` que devolve outro inode, arquivo apagado depois do handle é liberado), estouro da contagem, memória reservada antes (`ENOMEM` por injeção de falha de alocação) e várias threads |
| `test_ctl` | `vibefsctl` no núcleo: `scan` (duplicatas, disco faltando, snapshot, pendente), `grow` com um e vários discos, blocos de 4 e 64 KiB, recusas, teto do mapa, LUN ampliada, grow com thread escrevendo, parada em toda escrita (`vibefs_check`, montagem e repetição depois de cada uma), `recreate` (inclusive original e cópia montados juntos, e parada em toda escrita) e o canal de controle por socket em processo |
| `test_newfs.sh` | `newfs_vibefs` pela linha de comando e o GPT visto pelo `sfdisk` |
| `test_vibefsdebug.sh` | Todos os comandos do `vibefsdebug` e seus códigos de saída, inclusive `critical` e `critical -r` |
| `test_vibefsctl.sh` | `vibefsctl` pela linha de comando: uso, `scan`, `recreate`, `grow` desmontado, recusas, disco não em branco, disco que cresceu; `vibefsdebug check` depois de cada gravação |
| `test_matrix.sh` | Matriz de bloco de dados × região, com um e com três discos, validada pelo `vibefsdebug` |

## Integração FUSE (Linux, fora de `make test`)

`make test-fuse` (precisa de libfuse 3, `pkg-config`, `/dev/fuse` e `fusermount3`; sem eles o script avisa que não rodou e sai com 0) roda, nos builds normal e com sanitizers, primeiro `test_fusedrv` e depois `tests/test_fuse.sh`.

`tests/test_fusedrv.c` chama as operações do driver direto, com requisições feitas no teste: as funções do libfuse que leem e respondem a requisição são trocadas por outras que registram a resposta (só os cabeçalhos do libfuse, sem kernel nem `/dev/fuse`). Dá para fazer o que o kernel não faria nem sem ser root: qualquer uid e lista de grupos (inclusive mais de 64), criar sobre um nome que existe, resposta que o kernel não aceita, falta de memória no meio da operação (a injeção de `vibefs_user_alloc_fail_after`: a resposta é erro só se nada mudou), disco que recusa gravação (`fsync` e `fsyncdir` devolvem o erro), disco cheio (escrita curta, depois `ENOSPC`, e os dados aceitos conferem), leitura que falha no meio, números de dispositivo, tipos das entradas do `readdir`, contagens de `lookup` (inclusive `.` e `..` do `readdirplus`), `statfs`, `access`, modos de abertura e `O_DIRECT`. Cada teste termina desmontando: referência que uma operação não devolveu dá `EBUSY` ali.

`tests/test_fuse.sh` roda ainda, como superusuário, o que depende de ser root (dispositivos, donos, sticky, grupos de outros usuários, mais de 64 grupos); como usuário comum ele diz `SKIPPED` e conta na linha final (`N checks, F failed, S skipped`). Para rodar essa parte: `wsl -u root` no WSL, ou `sudo`. O script monta imagens de verdade (um e três discos) e usa `cp`, `ls`, `mv`, `ln`, `truncate`, `dd`, `find`, `stat`, `cmp`, `fallocate`; esparsos com `SEEK_HOLE`/`SEEK_DATA`, renomeação em lote, árvores profundas, arquivos grandes com `fsync`, `O_APPEND`, `O_DIRECT`, opções, só leitura, degradado, desmontagem por `fusermount3 -u` e por sinal, falha de disco (R30, `SIGUSR1`), `vibefsctl grow` com o sistema montado e `stress_vibefs` escrevendo (disco novo, disco que cresceu e outro novo; `-o noctl` recusa) e `vibefsdebug check` depois. `tests/fuse/fsx.c` (`fsx_vibefs`, aleatório contra um modelo, com `mmap`) e `tests/fuse/stress.c` (`stress_vibefs`, threads sobre nomes, dados e diretórios) são próprios, porque `pjdfstest`, `fsx` e `fsstress` não existem no WSL. A VM do NetBSD roda só `make test`.

Os scripts recebem o diretório do build como argumento e usam `$TMPDIR`
(padrão `/tmp`) para as imagens, que são arquivos esparsos.

## NetBSD (fora de `make test`)

Só rodam no NetBSD, como superusuário, e precisam do rump feito pelo make do
BSD (`os/netbsd/README.md`); onde não podem rodar o script de rump diz o que
falta e sai com 1 (com `VIBEFS_RUMP_SKIP_OK=1` sai com 0, "pulou"). `make
test-rump` roda o script e depois a bateria ATF.

- `tests/netbsd/test_rump_vibefs.sh BUILD RUMP_VIBEFS` (ou `make test-rump`):
  monta imagens com o `rump_vibefs` e confere as operações com as ferramentas
  do sistema e o `rump_helper.c` (516 verificações): nomes, links, `rename` em
  todos os casos, atributos, tempos, flags, `dd` e `cmp` de vários tamanhos,
  truncamento, esparso, `mmap` com escrita, `O_APPEND`, fifo usado, dispositivos
  com `rdev`, deslocamentos perto de 2^63, handles de arquivo, concorrência,
  disco cheio, diretório grande, montagens que têm de falhar, desmontagem,
  `vibefsdebug check`, nova sessão de leitura e escrita, só leitura e
  degradado com uma bateria de operações que têm de falhar, e duas imagens.
  Limites do puffs (cache de páginas própria, sem checagem de acesso por
  usuário, sem `statvfs` nem `fallocate`) estão em `docs/arquitetura.md`; o
  que o puffs esconde fica para os casos ATF abaixo e para o módulo do kernel.
- `tests/netbsd/fstest_vibefs.c`, `build_atf_vfs.sh` e `run_atf_vfs.sh`: o
  vibefs na bateria `tests/fs/vfs` do NetBSD (ATF). O primeiro é o gancho do
  framework (`newfs_vibefs` e montagem por `rump_sys_mount`); o segundo copia
  a bateria de `/usr/src/tests/fs` para um diretório de trabalho, acrescenta o
  vibefs a todos os testes e compila; o terceiro roda só os casos `vibefs_*`,
  um por vez, e conta. Os 74 casos passam, `t_rwtoro` inclusive (troca de modo,
  ver "Troca de modo de uma montagem" na especificação); `VFSTEST_XFAIL`
  (vazio por padrão) lista padrões de falha esperada; qualquer outra falha
  dá status 1.
- `tests/netbsd/test_kmod_vibefs.sh BUILD KMOD MOUNT_VIBEFS` (ou `make
  test-kmod`): o módulo do kernel de verdade, como root; um defeito do módulo
  pode parar a máquina. Quatro ciclos de `modload` e `modunload` com o
  `sysctl vfs.vibefs` conferido, `modunload` recusado com montagem, imagem pelo
  `vnd`, só leitura, 25 montagens em laço, a bateria de `test_rump_vibefs.sh`
  em modo nativo (`VIBEFS_NATIVE=mount_vibefs`, cada imagem num `vnd`),
  `fsx_vibefs.c` (aleatório contra um modelo: `read`, `write`, `truncate`,
  `mmap` com e sem `msync`, `fsync`, reabrir, `fallocate`) em paralelo e longo,
  `cp -R`, `diff -r`, `tar`, `mv` e `rm` em paralelo, `vibefsdebug check`,
  remontagem com o mesmo `md5`, e os contadores em zero depois de desmontar
  e antes do `modunload` (vazamento).
- `tests/netbsd/check_kmod_stack.sh [CADEIA [QUADRO]]` e `stackdepth.awk`:
  compila o módulo com `-fcallgraph-info=su` e falha se um quadro passa de
  2048 bytes ou a cadeia estática mais funda passa de 4608.
