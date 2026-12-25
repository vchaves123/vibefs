# Vibe FS — Documento de arquitetura

Dec 5, 2026 · @Vicente

## Resumo

O Vibe FS é um sistema de arquivos POSIX para NetBSD e Linux (via FUSE), com licença BSD. Ele foi desenhado para começar simples, numa máquina só, e crescer até vários servidores compartilhando os mesmos discos, sem nunca mudar o formato.

- Endereços de 64 bits; arquivos de até 8 EiB.
- Vários discos num só sistema de arquivos, que aumenta e diminui com ele montado.
- Journal físico de metadados, com dados em modo ordenado.
- Subvolumes montáveis individualmente.
- Autossuficiente: os discos bastam para importá-lo em outra máquina, sem nenhum arquivo de configuração externo.
- Formato pronto desde o início para cluster de discos compartilhados.

Este documento consolida as decisões de arquitetura tomadas até agora. É um projeto sem criticidade, construído aos poucos; por isso não há estimativas de esforço.

## Requisitos

Todos foram confirmados, exceto o R10, adiado. "Formato desde a 1" significa que as estruturas já existem no disco desde a fase 1, mesmo que a função venha depois.

| ID | Categoria | Requisito | Fase | Situação |
| --- | --- | --- | --- | --- |
| R01 | Redimensionamento | Aumentar e diminuir o sistema de arquivos montado, inclusive acrescentar e remover discos | 1 (aumentar); 2 (diminuir) | Confirmado |
| R02 | Integridade | Journal de metadados: recuperação em segundos depois de uma queda | 2 | Confirmado |
| R03 | Paralelismo | Vários servidores montando os mesmos discos ao mesmo tempo, sem mudar o layout nem reescrever o núcleo | Formato desde a 1; função na 3 | Confirmado |
| R04 | Capacidade | Endereços de 64 bits; arquivos até o limite do `off_t` (8 EiB) e volumes de exabytes | 1 | Confirmado |
| R05 | Capacidade | Número de arquivos sem limite fixado no `newfs` (inodes alocados sob demanda) | 1 | Confirmado |
| R06 | Capacidade | Diretórios com milhões de entradas, busca logarítmica e `readdir` estável durante alterações | 1 | Confirmado |
| R07 | Capacidade | Vários discos, de tamanhos diferentes, num mesmo sistema de arquivos | 1 | Confirmado |
| R08 | Integridade | Checksum CRC32C em todos os metadados, detectando blocos corrompidos, trocados ou de outro sistema de arquivos | 1 | Confirmado |
| R09 | Integridade | Uma queda nunca deixa um bloco usado por dois arquivos nem um arquivo apontando para lixo | 2 (com o journal); a liberação adiada de blocos já vale na 1 | Confirmado |
| R10 | Integridade | `fsck` que verifica e repara | 2 | Feito (journal, bitmaps e contadores, contagem de links, `lost+found`; ver `fsck_vibefs`) |
| R11 | Semântica | POSIX completo: permissões, links físicos e simbólicos, dispositivos, FIFOs, sockets, `rename` atômico, arquivo apagado ainda aberto | 1 | Confirmado |
| R12 | Semântica | Arquivos esparsos e pré-alocação (`posix_fallocate`) sem gravar zeros | 1 | Confirmado |
| R13 | Semântica | Nomes POSIX: até 255 bytes, qualquer byte exceto `/` e NUL, comparação byte a byte. Compatibilidade com Windows fica a cargo do Samba | 1 | Confirmado |
| R14 | Semântica | Datas com segundos de 64 bits e nanossegundos | 1 | Confirmado |
| R15 | Semântica | Previsão para atributos estendidos: `xattr_root` e flag `XATTR` reservados. ACLs POSIX ou NFSv4, se vierem, serão xattrs | Reservado desde a 1 | Confirmado |
| R16 | Semântica | Exportável por NFS, com identificadores de arquivo estáveis (inode + geração + subvolume) | 1 | Confirmado |
| R17 | Desempenho | Extents; arquivos, links e diretórios pequenos dentro do inode | 1 | Confirmado |
| R18 | Desempenho | TRIM em SSD, ao apagar arquivos e sob demanda | 2 | Confirmado |
| R19 | Portabilidade | Formato little-endian fixo, funcionando em qualquer arquitetura | 1 | Confirmado |
| R20 | Desempenho | Bloco de dados configurável no `newfs` (4 KiB a 16 MiB); bloco de metadados de 4 KiB | 1 | Confirmado |
| R21 | Portabilidade | Driver FUSE no Linux, módulo do kernel e rump no NetBSD 11, e ferramentas próprias | 1 | Confirmado |
| R22 | Evolução | Recursos novos por flags `compat`, `ro_compat` e `incompat`; driver antigo nunca corrompe disco mais novo | 1 | Confirmado |
| R23 | Licença | Licença BSD, sem código copiado do Linux | Todas | Confirmado |
| R24 | Organização | Subvolumes: árvores independentes, montáveis individualmente, compartilhando o espaço livre | Formato desde a 1; função na 2 | Confirmado |
| R25 | Portabilidade | Autossuficiente: os discos bastam para achar todos os membros e montar em outra máquina; proteção contra montagem dupla (multihost) | 1 | Confirmado |
| R26 | Proteção | Disco inteiro usado aparece como partição GPT do tipo Vibe FS, com o nome do sistema de arquivos, para nunca parecer vazio; partição e LV são usados direto, sem GPT; crescimento de LUN e de LV com tudo montado | 1 | Confirmado |
| R27 | Desempenho | mmap, E/S direta (O\_DIRECT) e Concurrent I/O (CIO), ativado por opção de montagem ou por flag no inode | 1 (mmap e DIO); 2 (CIO) | Confirmado |
| R28 | Snapshots | Congelamento para snapshots de storage, LVM e fss; snapshots nativos somente leitura por redirect-on-write, com espaço reservado no formato | 2 (congelamento); formato desde a 1; nativo depois | Confirmado (nativo adiado) |
| R29 | Snapshots | Snapshot por storage: congelamento com prazo máximo e marca nos rótulos; vibefsctl recreate para montar cópias, inclusive na mesma máquina do original; detecção de duplicatas e de cópias incompletas | 1 (recreate, detecção, formato); 2 (congelamento) | Confirmado |
| R30 | Disponibilidade | Sobreviver à desconexão de um disco: um erro de E/S persistente deixa o sistema só leitura; com o disco de volta, mesmo com outro nome de dispositivo, o sistema remonta e volta a ser usado | 1 (só leitura e remontagem com `vibefsdebug check`); 2 (replay do journal) | Confirmado |
| R31 | Integridade | Metadados críticos da região 0 em duas cópias: num disco só, a segunda longe da primeira (no meio ou no fim do disco); com dois ou mais discos, em discos distintos. Um setor ruim nesses metadados, ou a perda do disco da região 0, não derruba o sistema | 1 | Confirmado |
| R32 | Segurança | Resistente a imagem maliciosa: discos montados, verificados ou examinados podem ter sido adulterados para explorar o código. Todo campo lido do disco é validado antes do uso; nenhum conteúdo de disco pode corromper memória, derrubar o sistema, travá-lo em laço ou esgotar recursos | 1 e 2 | Confirmado (auditoria e fuzzing em andamento) |

## Princípios de design

- **Um formato, várias fases.** Tudo o que as fases futuras precisam no disco existe desde a fase 1, reservado ou ligado por flag. Evoluir nunca exige reformatar.
- **Endereços lógicos.** Extents e números de inode apontam para regiões lógicas; o mapa de regiões traduz para disco e posição. Mover uma região de disco não altera nada acima dele.
- **Uma só árvore B+ genérica** para extents, diretórios, grupos de inodes e tabelas de sistema.
- **Todo bloco de metadados se identifica:** magic, checksum, endereço próprio e versão. Todo bloco de metadados de 4 KiB começa com o mesmo cabeçalho comum de 64 bytes, inclusive os do mapa de bits e os dos arquivos de sistema vetoriais; a exceção são os blocos de inodes, em que cada inode se identifica sozinho.
- **Checksum ligado ao sistema de arquivos:** o CRC32C de toda estrutura usa uma semente derivada do `meta_uuid` e é calculado com o próprio campo de checksum zerado. Um bloco ou inode de outro sistema de arquivos falha no checksum mesmo sem campo `fs_id`.
- **Versão por bloco, não por log.** O replay é idempotente e continua seguro quando há vários logs, um por servidor.
- **Núcleo portátil, sistema operacional só na borda.**
- **Proteção contra falha de disco fica fora do sistema de arquivos:** RAID por hardware ou storage externo protegido. A exceção são os metadados críticos da região 0, que têm duas cópias (R31).
- **O disco é dado hostil (R32).** CRC32C e SipHash detectam acidentes, não adulteração: quem monta a imagem recalcula todos. A segurança vem de validar cada campo (limites, contagens, níveis, endereços, ciclos, sobreposição), na leitura e a cada releitura do disco, sem asserção que o conteúdo consiga disparar.
- **O que R32 não promete.** A integridade dos dados de uma imagem adulterada: um arquivo dela pode apontar para blocos de metadados, ou o mapa de bits dá-los como livres, e uma gravação os altera. Quem fez a imagem já podia pôr esse conteúdo nela; o que tem de valer é que **toda releitura do disco é validada como a primeira**. Descobrir o cruzamento é trabalho do `vibefsck`.
- **Os discos se bastam.** Nenhuma informação necessária para montar fica fora deles.

### Lições aproveitadas

| Origem | O que veio dela |
| --- | --- |
| JFS | Extents, árvore B+ em diretórios, journal só de metadados |
| GPFS | Regiões de alocação, logs por nó, tokens, metanode, quórum com disco de desempate, cercamento por SCSI-3 PR, sub-blocos (futuro) |
| ext4 e XFS | Flags de recurso, checksums de metadados, grupos de inodes com máscara de livres |
| ZFS | Importação sem configuração externa, proteção multihost, propriedades por subvolume |
| FFS e WAPBL (NetBSD) | Convenções de ferramentas e integração do journal com o buffer cache (para estudo) |

## Formato no disco

Todos os inteiros são little-endian (R19). Valores do sistema operacional nunca vão crus para o disco: flags de inode, `rdev` e tipos têm codificação própria, fixada aqui, e a camada de SO traduz.

### Magics

Cada tipo de estrutura tem um magic de 4 caracteres ASCII, gravados nessa ordem e legíveis num hexdump. A versão do formato começa em 1.

| Estrutura | Magic |
| --- | --- |
| Superbloco | `VIBE` |
| Bloco da lista de membros | `VMEM` |
| Cabeçalho de região | `VREG` |
| Bloco do mapa de bits | `VBMP` |
| Nó de árvore B+ (a árvore é dita pelo campo "tipo") | `VBTN` |
| Bloco de arquivo de sistema vetorial (o arquivo é dito pelo campo "tipo") | `VSYS` |
| Inode | `VINO` |
| Slot de batimento | `VHBT` |

### Unidades

| Unidade | Tamanho | Observação |
| --- | --- | --- |
| Bloco de metadados | 4 KiB, fixo na fase 1 | Unidade de endereçamento e do mapa de bits. O superbloco tem campo para até 64 KiB no futuro |
| Bloco de dados | 4 KiB a 16 MiB, potência de 2, escolhido no `newfs`, padrão 4 KiB | Só impõe que cada extent de dados comece alinhado a ele e tenha tamanho múltiplo dele. Extents de arquivos de sistema e nós de árvore são metadados: unidade de 4 KiB, sem esse alinhamento |
| Inode | 512 bytes | 8 por bloco de metadados; tamanho gravado no superbloco |
| Região | 256 MiB a 64 GiB, potência de 2, padrão 1 GiB | Mínimo de 64 blocos de dados por região; a última de cada disco pode ser menor |

### Endereços

- **Endereço de bloco (64 bits):** número lógico da região nos 32 bits altos e o bloco de 4 KiB dentro da região nos 32 bits baixos.
- **Número de inode (64 bits):** número lógico da região nos 32 bits altos, depois o bloco dentro da região e a posição do inode no bloco (3 bits).
- Como os dois são lógicos, mover uma região inteira para outro disco não muda nenhum endereço nem número de inode.

### Layout de cada disco

Quando recebe um disco inteiro, o Vibe FS o ocupa dentro de uma partição GPT própria, criada pelas ferramentas; numa partição ou num LV, ocupa o dispositivo desde o primeiro byte, sem GPT (ver "Partições e LVs"). Os endereços do Vibe FS contam a partir do início da partição ou do volume. A tabela abaixo é a do disco inteiro; sem GPT, faltam a primeira e a última linha.

| Posição | Conteúdo |
| --- | --- |
| Disco, 0 a 1 MiB | MBR protetor, cabeçalho e entradas do GPT |
| Partição, 0 a 64 KiB | Livre, para boot |
| Partição, 64 KiB a 128 KiB | Rótulo primário: superbloco e lista de membros |
| Partição, 128 KiB a 1 MiB | Reservado |
| Partição, a partir de 1 MiB | Regiões do disco, cada uma começando alinhada a max(1 MiB, bloco de dados) |
| Partição, últimos 64 KiB | Rótulo de reserva |
| Disco, fim | Cópia de reserva do GPT |

### GPT protetor

Como no GPFS, todo disco usado pelo Vibe FS aparece para qualquer ferramenta como uma partição ocupada, nunca como disco vazio. Isso evita que alguém use o disco sem saber que ele pertence a um sistema de arquivos, possivelmente em cluster.

- Quando `newfs_vibefs` ou `vibefsctl` recebem um disco inteiro, gravam eles mesmos um GPT completo, com a tabela padrão de 128 entradas e uma única partição. Ela começa em 1 MiB e termina no último limite de 1 MiB antes da cópia de reserva do GPT.
- **Tipo da partição:** `340CE0FB-831E-4607-98EB-45A4EB1CB6D5`, GUID próprio do Vibe FS.
- **GUID da partição:** o `dev_uuid` do disco, a mesma identidade do rótulo do Vibe FS.
- **GUID do disco:** aleatório, gerado no `newfs` e de novo no `recreate`.
- **Nome da partição:** `vibefs:<nome do sistema de arquivos>`. `gpt show`, `lsblk`, `fdisk` e `parted` mostram a quem o disco pertence. O GPT limita o nome a 36 caracteres; por isso o nome do sistema de arquivos tem no máximo 29 caracteres, de `[A-Za-z0-9._-]`.
- **Setor lógico:** o do disco, informado pelo sistema operacional; em arquivos de imagem, 512 bytes por padrão, ou 4096 por opção.
- O `vibefsctl scan` filtra os discos candidatos pelo tipo GPT antes de ler rótulos.
- Imagens em arquivo servem para teste e se tratam como disco inteiro.

### Partições e LVs

Decisão de 25/12/2026, que substitui a de 18/12 ("sempre o disco inteiro"): o Vibe FS trabalha também sobre uma partição ou um volume lógico, e ali um GPT não faz sentido. As ferramentas decidem pelo dispositivo que receberam:

- **Disco inteiro** (disco, LUN, multipath, MD, loop, arquivo de imagem): grava o GPT, como acima.
- **Partição ou volume** (no Linux, partição do kernel ou volume do device mapper que não seja multipath; no NetBSD, wedge, volume `dm` ou partição de disklabel diferente da partição do disco inteiro): usa o dispositivo direto, sem GPT.

Sem GPT:

- O rótulo primário fica a 64 KiB do começo do dispositivo e o de reserva nos últimos 64 KiB do tamanho que o **primário registra** (`sb_dev_size`). Assim um volume ampliado, e ainda não crescido pelo `vibefsctl grow`, continua abrindo. Limite: se o volume foi ampliado e o primário está danificado, a reserva não é procurada no lugar antigo; e, se o volume já teve um sistema maior e depois foi reduzido, formatado e ampliado de novo, a reserva do sistema antigo pode estar no novo fim e ser aceita quando o primário do novo falha.
- A lista de membros guarda o tamanho antigo do volume até as regiões novas estarem registradas: é assim que um grow interrompido é planejado de novo.
- Ao abrir, um rótulo válido a 64 KiB do dispositivo diz que não há GPT; um GPT que ainda apareça é resto antigo e é ignorado.
- **Crescer** (`lvextend` e depois `vibefsctl grow`, montado ou não): grava primeiro a reserva no novo fim, depois o primário com o tamanho novo, e só então zera a reserva antiga. Só depois entram as regiões novas, na ordem normal do grow.
- **Formatar** apaga o começo do volume (até o rótulo), para um GPT, rótulo ou superbloco antigo não valer depois. Sem `-f`, a ferramenta recusa um dispositivo com rótulo do Vibe FS, tabela de partições ou outro sistema de arquivos reconhecido (ext2/3/4, XFS, btrfs, F2FS, NTFS, FFS, swap, LVM, LUKS, RAID do Linux).
- Ferramentas que não conhecem o Vibe FS podem mostrar o volume como vazio. É o preço de não haver GPT; o `vibefsctl scan` o reconhece.
- Os discos de um mesmo sistema de arquivos podem ser misturados: discos inteiros, partições e LVs.

### Layout de uma região (exemplo com 1 GiB)

| Bloco | Conteúdo |
| --- | --- |
| 0 | Cabeçalho da região |
| 1 a 9 | Mapa de bits do espaço: 1 bit por 4 KiB |
| 10 em diante | Qualquer coisa: dados, grupos de inodes, nós de árvore B+ |

Cada bloco do mapa de bits tem o cabeçalho comum de 64 bytes e cobre 4032 × 8 = 32.256 blocos. O número de blocos do mapa é o necessário para cobrir a região inteira: 9 numa região de 1 GiB, 521 numa de 64 GiB. Os bits que sobram no último bloco do mapa não correspondem a nada e ficam marcados como ocupados.

O mapa de bits ocupa sempre o espaço de uma região cheia, mesmo na última região de um disco, que pode ser menor. Assim essa região pode ser estendida quando o disco cresce. A última região só existe se couberem nela pelo menos 64 blocos de dados antes do rótulo de reserva.

O alinhamento dos extents de dados ao bloco de dados conta a partir do início da região; como as regiões começam alinhadas no disco, isso equivale ao alinhamento físico.

O cabeçalho da região guarda: magic, checksum, número lógico, versão, estado, tipo (reservado), dono (slot do nó, reservado para a fase 3), blocos livres, inodes livres, dica do maior trecho livre e raiz da árvore de grupos de inodes.

A **região 0** guarda os inodes de sistema: mapa de regiões, resumo de espaço livre, tabela de dispositivos, tabela de subvolumes, lista de órfãos, tabela de logs, tabela de nós e área de batimento.

## Superbloco, rótulo e flags

Todo disco carrega o superbloco completo no rótulo primário e no de reserva. Ao montar, vale o de maior geração com checksum válido.

### Superbloco (4 KiB, com checksum)

| Grupo | Campos |
| --- | --- |
| Identidade | magic, versão do formato, `fs_uuid`, nome (até 29 caracteres), data de criação, meta\_uuid (carimbo fixo gravado nos metadados) |
| Geometria | bloco de metadados, bloco de dados, tamanho da região, tamanho do inode |
| Recursos | `compat`, `ro_compat` e `incompat`, 64 bits cada |
| Raízes | inodes do mapa de regiões, do resumo de espaço livre, da tabela de dispositivos, da tabela de subvolumes, da lista de órfãos e da tabela de logs. Reservados: tabela de nós, área de batimento, cotas |
| Estado | limpo ou sujo, geração do superbloco, contador global de geração de inodes, semente do hash de diretórios (128 bits), época atual de snapshot (reservada), datas e contagem de montagens |
| Cópias de storage | Marca de congelamento (identificador de 64 bits, data, máquina, texto); origem da cópia (fs\_uuid do original, identificador de congelamento, data) |

### Parte própria de cada disco no rótulo

- `dev_uuid`, índice e tamanho do disco.
- Posição física atual da região 0.
- **Lista de membros:** UUID, índice e tamanho de todos os discos do conjunto, até cerca de 1.900 discos. Mesmo faltando o disco da região 0, a varredura diz exatamente quais discos faltam.
- UUID da máquina que montou por último (proteção multihost).

### Flags de recurso conhecidas

| Flag | Tipo | Significado |
| --- | --- | --- |
| `LOG` | incompat | Há journal; um driver sem suporte a journal não monta |
| `RECOVER` | incompat | O journal precisa de replay antes de montar |
| `CLUSTER` | incompat | Sistema de arquivos em modo cluster; driver de nó único não monta |
| `SUBVOL` | ro\_compat | Há subvolumes; driver antigo só monta como somente leitura, para não criar links entre subvolumes |
| `XATTR` | ro\_compat | Reservada para atributos estendidos |
| `MULTIHOST` | compat | Batimento ativo contra montagem dupla; ligada por padrão no `newfs` |

## Regiões e alocação

A região é a unidade de alocação, a unidade que se move ao diminuir o sistema de arquivos e, na fase 3, a unidade de posse de cada servidor.

### Mapa de regiões

Arquivo de sistema na região 0: um vetor indexado pelo número lógico da região, com entradas de 32 bytes.

| Campo | Conteúdo |
| --- | --- |
| Disco | Índice na tabela de dispositivos |
| Posição física | Onde a região começa no disco |
| Tamanho | Em blocos de 4 KiB |
| Estado | Ativa, esvaziando ou retirada |
| Tipo | Reservado: misto, só metadados ou só dados |

### Resumo de espaço livre

Arquivo de sistema próprio, separado do mapa de regiões: um vetor indexado pelo número lógico da região, com blocos livres, inodes livres e maior trecho livre de cada uma.

O resumo é só uma dica e não passa pelo journal. Os contadores oficiais ficam no cabeçalho de cada região. Se o sistema caiu sujo, o resumo é recalculado na montagem. Isso evita que toda alocação grave num bloco disputado, o que pesaria muito na fase 3.

Ele fica fora do mapa de regiões porque um bloco gravado no lugar, sem journal, não pode conter também dados que passam pelo journal: a gravação levaria para o disco alterações ainda não confirmadas.

### Tabela de dispositivos

Para cada disco: `dev_uuid`, índice, tamanho e estado. O caminho (`/dev/wd1`) não é gravado; o disco é reconhecido só pelo UUID.

### Cópia dupla dos metadados críticos da região 0 (R31)

A região 0 guarda o que descreve todo o resto. Três estruturas dela são **críticas**, porque sem elas os discos restantes não se deixam nem descrever:

1. o **bloco de inodes de sistema**: o bloco do primeiro grupo de inodes da região 0 que guarda os oito inodes de sistema (slots 0 a 7: mapa de regiões, resumo de espaço livre, tabela de dispositivos, tabela de subvolumes, lista de órfãos, tabela de logs, tabela de nós e área de batimento). Ele carrega as raízes das árvores de subvolumes e de órfãos e os extents dos arquivos vetoriais;
2. todos os blocos do **mapa de regiões**;
3. todos os blocos da **tabela de dispositivos**.

Não são críticos, e portanto não têm cópia: o resumo de espaço livre (é só uma dica, recalculada); os nós das árvores de subvolumes, de órfãos e de grupos de inodes e os grupos de inodes em si (as árvores são copy-on-write e os nós mudam de lugar a cada gravação, o que pediria uma segunda árvore); o cabeçalho e o mapa de bits da região 0 e a área de batimento. Por isso o R31 garante que, **perdido o disco da região 0 ou um setor dessas três estruturas, o sistema de arquivos continua descrito por inteiro** (regiões, discos, onde está cada arquivo de sistema): abre com `-o degraded`, só leitura, e o `vibefsdebug` mostra e confere o que sobrou. O que mora fisicamente na região 0 (o diretório raiz, a tabela de subvolumes, os grupos de inodes dela) continua no disco que se perdeu e dá erro de E/S; recuperar isso depende do `fsck_vibefs` e de um journal, e fica fora desta etapa.

**Onde fica a segunda cópia.** Numa faixa de blocos consecutivos nos últimos blocos da **última região do último disco**. Com dois ou mais discos, é outro disco que o da região 0, que nasce no primeiro. Com um disco e mais de uma região, é outra região que a 0, no fim do disco. Com uma região só, é o fim da região 0, o fim do disco, longe do começo dela, onde ficam as originais. O superbloco aponta para a faixa por **disco e posição física** (`crit_dev`, `crit_pos`, `crit_blocks`), e não por endereço lógico, porque para resolver um endereço lógico seria preciso o mapa de regiões, justamente o que a cópia protege; o rótulo de qualquer disco basta para achá-la, como acontece com a região 0. Os blocos da faixa ficam marcados como em uso no mapa de bits da região em que estão, e o `vibefsdebug check` os conta como pertencentes à cópia. Com bloco de dados maior que 4 KiB, a faixa ocupa os últimos blocos de 4 KiB da região e o resto do último bloco de dados fica para metadados, como já acontece no começo da região 0.

**O que a faixa tem.** O bloco *i* da faixa é a cópia do bloco crítico *i*, na ordem: o bloco de inodes de sistema, os blocos do mapa de regiões na ordem do arquivo e os blocos da tabela de dispositivos na ordem do arquivo. A cópia tem **os mesmos bytes** do original, então cada bloco se confere sozinho onde estiver (magic, checksum, endereço próprio, `fs_id`, dono, tipo e posição no arquivo) e a faixa não precisa de diretório próprio: os inodes de sistema, que são o primeiro bloco dela, dizem de onde vieram os outros. Por isso o mapa de regiões e a tabela de dispositivos têm de ter todos os extents dentro do inode (até 14) e na região 0; o tamanho da faixa tem de ser exatamente 1 mais os blocos dos dois arquivos, e quem um dia aumentar esses arquivos (`vibefsctl grow` além do que os blocos atuais comportam) tem de montar uma faixa nova, gravá-la, dar flush e só então trocar o superbloco nos rótulos, na ordem de sempre, antes de liberar a antiga.

**Regra de gravação.** Gravar um bloco crítico é: original, flush do disco dele, segunda cópia, flush do disco dela. A gravação só volta com as duas em armazenamento estável. A cada instante antes disso, no máximo uma das cópias está sendo alterada e a outra guarda um bloco completo, então uma queda, ou uma gravação cortada no meio de um bloco, nunca deixa as duas inválidas. Se qualquer das duas gravações falha, o erro volta e o cache mantém o bloco sujo para tentar de novo; se o disco da cópia falta, a gravação é recusada (`ENXIO`), porque um bloco crítico gravado uma vez só não sobreviveria. Os demais blocos não pagam nada: uma escrita, sem flush.

**Regra de leitura.** Leem-se as duas cópias. Vale a que passa nas verificações; se as duas passam, a de **versão maior** (a versão do cabeçalho do bloco, ou a do inode), e no empate o original. O bloco de inodes é julgado **inode por inode**, porque cada inode tem checksum e versão próprios: o resultado pode juntar inodes de uma cópia e de outra. Uma cópia que não passa, ou que não se lê, é ignorada enquanto a outra passar. Se nenhuma passa, devolve-se o que se pôde ler (o chamador recusa o bloco, como qualquer bloco danificado) ou o erro de E/S.

**Reparo.** Na montagem de gravação, depois de os rótulos ficarem sujos e antes de o cache existir, e no `vibefsdebug critical -r`, a cópia que perdeu (inválida, ilegível ou de versão menor) é regravada a partir da que venceu, **original primeiro**, cada gravação com flush, de modo que a cópia que está mudando nunca é a única boa; depois de uma falha numa cópia não se mexe na outra. Falha ao regravar não impede a montagem (vai para o log, e o sistema segue com uma cópia boa); um bloco ruim nas duas cópias recusa a montagem de gravação (`EIO`), que `-f` força. A montagem só leitura não grava nada e não repara. O `vibefsdebug check` aponta cada cópia ruim, a divergência entre cópias válidas, o bloco ruim nas duas, a faixa fora de qualquer região ou em cima de outra estrutura, e a faixa no disco da região 0 quando há outro disco.

**Travas.** Nenhuma trava nova: a descrição da faixa é lida na abertura e depois só se consulta, e os únicos que gravam um bloco crítico são o escritor do cache, que grava um bloco de cada vez, e o reparo da montagem, que roda antes de o cache existir; os dois nunca gravam o mesmo bloco ao mesmo tempo. Uma leitura que cruza com uma gravação em andamento vê o bloco velho, o novo ou uma cópia que não passa nas verificações, e em todos os casos a outra cópia está inteira. A ordem das travas (resumo, região, pendências, travas do cache) não muda, e o código crítico não pega nenhuma delas. O alocador não muda: a faixa está marcada em uso no mapa de bits e ele nunca a oferece.

### Espaço livre

- Mapa de bits por região, 1 bit por 4 KiB. Tamanho fixo, fácil de verificar e de casar com o journal de blocos.
- A dica do maior trecho livre no cabeçalho evita varrer o mapa atrás de espaço contíguo.
- Um bloco liberado só volta a ficar disponível depois que a transação que o liberou chegou ao disco (R09). Na fase 1, sem journal, vale o `sync` (ver "Alocador").

### Inodes

- Não há tabela fixa (R05). Os inodes nascem em grupos de 64, ou 32 KiB contíguos, alocados como qualquer outro bloco.
- Cada região tem uma árvore de grupos: a chave é o início do grupo e o valor é uma máscara de 64 bits com os inodes livres.
- Um grupo totalmente livre devolve o espaço à região.
- Cada inode alocado recebe a geração do contador global do superbloco. Assim, um número de inode reaproveitado nunca repete uma geração antiga, e um cliente NFS com identificador velho recebe `ESTALE`.
- O inode liberado fica no disco na forma livre (modo 0), com a mesma geração.

### Política do alocador

- Diretório novo vai para a região com mais espaço livre.
- Arquivos e seus inodes ficam na região do diretório pai, nos mesmos grupos de inodes, para manter tudo próximo.
- Na fase 3, cada servidor aloca nas regiões que possui.
- **Reserva.** O alocador guarda uma reserva que dado de arquivo nunca usa: 1/256 das regiões ativas, entre 1 MiB e 1 GiB e no máximo 1/8 do total (calculada na montagem e de novo quando o disco cresce; não está no formato). Num sistema de arquivos que grava a árvore nova antes de soltar a antiga, apagar um arquivo, truncar e o reparo do `fsck_vibefs` (fase 2) precisam de blocos livres justamente quando o disco está cheio. Os metadados podem usar a reserva; criar nome ou inode (`create`, `mkdir`, `mknod`, `symlink`, `link`) devolve `ENOSPC` quando só ela resta, para uma sequência de criações não comê-la. `statvfs`: `bfree` é o livre de verdade e `bavail` é `bfree` menos a reserva (zero num disco cheio), como o `minfree` do FFS. Os testes que contam cada bloco montam com `ma_no_reserve`.

### Alocador

O alocador existe só na montagem de gravação e trabalha sobre o cache de metadados.

- Busca de espaço: primeiro trecho livre a partir de um alvo, dando a volta na região. Se há trecho do tamanho pedido, ele é usado; senão, o maior trecho que não fique abaixo do mínimo pedido.
- Escolha da região: primeiro a região do alvo. Se ela não tem o espaço, o disco: o do alvo, a menos que outro esteja 10 pontos percentuais ou mais livre; sem alvo, o de maior **percentual** livre. Nele, a região ativa com mais blocos livres; no empate, a de menor número.
- **Equilíbrio entre discos.** Vale o percentual livre de cada disco, não os bytes (um disco pequeno não é preterido por ser pequeno). Diretório novo vai para o disco com maior percentual livre. Arquivo novo fica com o inode junto do diretório pai, e o dado também, a menos que esse disco esteja 10 pontos percentuais ou mais cheio que o mais vazio: então o dado vai para o mais vazio. Blocos seguintes de um arquivo continuam junto dos anteriores. Com um disco só, nada disso se aplica. A medida dos discos é refeita a cada 64 arquivos, depois de gravado 1% do menor disco, quando o mapa de regiões muda e a cada montagem; nada muda no formato. Dados já gravados não são movidos.
- Dados ocupam sempre blocos de dados inteiros e alinhados. Com bloco de dados maior que 4 KiB, um bloco de metadados vai primeiro para um bloco de dados já usado em parte, para não quebrar blocos de dados inteiros.
- Para cada bloco do mapa de bits, o alocador guarda na memória quantos bits livres ele tem e pula os cheios sem lê-los.
- Liberação adiada: um bloco liberado só fica livre depois do `sync` seguinte que gravou tudo, o que levou ao disco a mudança que deixou de apontar para ele. Exceção: um bloco alocado e liberado sem que nenhum bloco tenha ido ao disco nesse meio-tempo fica livre na hora, porque nada no disco pode apontar para ele.
- Sem espaço, mas com blocos pendentes, o alocador faz um `sync` e tenta de novo.
- Contagem das pendências: uma sequência de blocos tirada da lista de pendências para ser liberada continua contada como pendente (`a_pending`) e como "em liberação" (`a_inflight`) até ser entregue ao mapa de bits; se a entrega falha, ela volta à lista. O `sync` é uma barreira: depois de entregar o que pode, espera até que nenhuma thread esteja com blocos em liberação, de modo que, quando ele volta, tudo o que estava pendente antes dele já está livre (ou continua na lista, se falhou). Sem isso, o `sync` de uma thread podia voltar enquanto outra ainda segurava blocos que ele deveria ter liberado, e a contagem de pendências e de blocos livres ficava momentaneamente errada.
- Devolver inode: `vibefs_alloc_free_inode` regrava o bloco do inode como livre e limpa o bit do grupo; `vibefs_alloc_abandon_inode` limpa só o bit, sem E/S no bloco, para o inode que acabou de ser alocado e cujo bloco não pôde ser gravado.
- Uma queda perde os blocos pendentes: ficam marcados em uso sem dono. É inofensivo, e `vibefsdebug check` aponta.
- Geração de inodes: toda alocação de inode pega o próximo valor do contador global. O superbloco guarda um teto, reservado em lotes de 65536 (ajustável na montagem) e gravado nos rótulos antes que qualquer geração do lote seja entregue. Na desmontagem limpa, o superbloco guarda o próximo valor; depois de uma queda, o contador recomeça do teto.
- Resumo de espaço livre: mantido na memória e gravado só no `sync` e na desmontagem. Numa montagem forçada depois de queda, é refeito a partir dos cabeçalhos das regiões.
- Um cabeçalho de região que discorda do seu mapa de bits é corrigido a partir do mapa na primeira vez que a região é usada.
- Os blocos que a árvore de grupos de inodes deixa de usar só são liberados depois que o cabeçalho da região, que aponta para a raiz nova, foi para o cache. Se o cabeçalho não pôde ser gravado, esses blocos ficam perdidos, como numa queda.
- Um bloco do resumo de espaço livre danificado é refeito inteiro, a partir da memória, no `sync` seguinte.
- Quando um grupo de inodes inteiro é devolvido, os blocos dele só são liberados depois que o cabeçalho da região foi para o cache, como os nós da árvore.
- Erro de leitura ou de gravação ao mexer numa região: o erro passageiro (sem memória, falha de E/S) não marca a região como danificada, e a busca de espaço segue para a região seguinte; uma região cujos contadores não puderam ser lidos na montagem só é usada se nenhuma outra tiver espaço, e usá-la lê os contadores. A árvore de grupos é copy-on-write e só troca de raiz quando a mudança inteira termina, então uma mudança que falhou sem trocar a raiz não deixa a região danificada (podem sobrar blocos de nós já gravados, que um `vibefsdebug check` recupera). Uma mudança que precisa ser desfeita depois de feita (a geração não pôde ser dada, o inode não pôde ser gravado) é desfeita na árvore, e a região passa a apontar para a raiz que a árvore tem agora, com o cabeçalho regravado antes de os nós das duas mudanças serem liberados. Nó ilegível por estar danificado no disco, raiz que mudou numa mudança que falhou, desfazer que falha, ou mapa de bits que não volta ao que era: a região não é mais usada até a próxima montagem. Região achada danificada ao ser carregada entra na mesma conta. Os blocos que não puderam ser liberados ficam perdidos até um `vibefsdebug check`.
- Travas: uma por região, que cobre cabeçalho, mapa de bits e árvore de grupos de inodes; uma global para o resumo e outra para o contador de gerações. O alocador nunca segura duas travas de região ao mesmo tempo.

## Inodes

Cada inode tem 512 bytes: 192 de cabeçalho e 320 de área de dados.

### Cabeçalho (192 bytes)

| Offset | Campo | Bytes | Observação |
| --- | --- | --- | --- |
| 0 | magic | 4 | Identifica o inode |
| 4 | checksum CRC32C | 4 | R08 |
| 8 | número do próprio inode | 8 | Detecta inode gravado no lugar errado |
| 16 | versão | 8 | Contador que sobe a cada alteração; usado no replay do journal |
| 24 | geração | 8 | Identificador NFS (R16); 64 bits, para que o contador global não dê a volta |
| 32 | modo (tipo + permissões) | 2 |  |
| 34 | formato da área de dados | 1 | Ver tabela abaixo |
| 35 | reservado | 1 |  |
| 36 | flags | 4 | Codificação própria das flags de usuário e de sistema (imutável, só-acréscimo, nodump etc.), traduzida para as `chflags` do NetBSD e os atributos do Linux |
| 40 | uid e gid | 4 + 4 | 32 bits cada |
| 48 | nlink | 4 |  |
| 52 | flags internas | 4 | Flags do próprio Vibe FS, como `CIO` e `SYSTEM` |
| 56 | tamanho em bytes | 8 | Até 8 EiB (R04) |
| 64 | blocos ocupados | 8 | Em unidades de 4 KiB |
| 72 | atime, mtime, ctime, btime | 4 × 12 | Segundos (64 bits) + nanossegundos (32 bits) |
| 120 | rdev | 8 | Arquivos de dispositivo: maior e menor, 32 bits cada |
| 128 | inode pai | 8 | Exato para diretórios; dica para arquivos (primeiro pai, se houver links físicos) |
| 136 | `xattr_root` | 8 | Reservado (R15) |
| 144 | época da última cópia | 8 | Reservado para snapshots; zero = nenhum snapshot |
| 152 | `subvol_id` | 4 | R24 |
| 156 | reservado | 36 | Folga para cotas, projeto, cluster |

### Formatos da área de dados (320 bytes)

| Formato | Uso |
| --- | --- |
| Inline | Arquivo, link simbólico ou diretório com até 320 bytes guardados no próprio inode |
| Extents no inode | Cabeçalho de 8 bytes e até 13 extents |
| Árvore de extents | Raiz da árvore B+ genérica |
| Árvore de diretório | Raiz da árvore de nomes |

### Extent (24 bytes)

| Campo | Bytes | Conteúdo |
| --- | --- | --- |
| Deslocamento no arquivo | 8 | Em unidades de 4 KiB |
| Endereço | 8 | Lógico: região + bloco |
| Comprimento | 4 | Em unidades de 4 KiB, até 16 TiB por extent |
| Flags | 4 | 8 bits de flags, incluindo "não escrito" (pré-alocação do R12 e blocos de dados grandes parcialmente gravados); 24 bits reservados para a época de nascimento, usada por snapshots |

- Trecho sem extent é buraco e lê zeros (arquivo esparso).
- Com bloco de dados grande, gravar 4 KiB no meio de um bloco novo não exige ler e regravar nada: o bloco inteiro é alocado e o resto fica marcado como "não escrito".
- Um arquivo pequeno demais para o inline mas menor que o bloco de dados ocupa um bloco de dados inteiro. Sub-blocos, como no GPFS, ficam para uma flag futura.

### Arquivos apagados ainda abertos

Entram na lista de órfãos (árvore B+ de sistema). Depois de uma queda, a montagem libera esses arquivos. Truncamentos gigantes que não terminaram também ficam registrados ali e continuam sozinhos.

- **Registro:** chave = número do inode; valor = operação (1 = apagar, 2 = truncar), 4 bytes reservados e um argumento (para truncar, o tamanho final). A lista é a árvore de sistema da raiz `sb_orphans`; o `i_blocks` do inode dessa raiz conta os nós.
- **Apagar:** o arquivo sem nenhum link (`nlink == 0`) que continua aberto ganha o registro "apagar" (`vibefs_ic_orphan`). A última referência libera os dados, depois o inode e por fim remove o registro. O registro só é gravado com `nlink == 0`. Vale também para um diretório removido (`rmdir`) que continua aberto: ele fica com `nlink == 0`, todas as operações de nomes nele dão `ENOENT`, e a última referência libera os nós da árvore (se houver) e o inode. Se uma referência é solta enquanto outras continuam e o arquivo já não tem links, `vibefs_ic_put` grava o registro nessa hora (uma vez só), porque quem ficou com a última referência pode ser quem apaga e uma queda antes disso não pode vazar o arquivo. Montagem só de leitura nunca apaga nem grava: a última referência apenas esquece o inode (sem deixá-lo na memória) e o registro fica para a próxima montagem de gravação.
- **Truncar:** diminuir um arquivo que tem árvore de extents grava antes o registro "truncar" (melhor esforço: se não houver espaço para o registro, o truncamento segue sem ele). O registro sai quando a liberação termina, com sucesso ou com erro: um truncamento que falhou e devolveu erro ao chamador não pode ser retomado depois, pois cortaria dados gravados desde então (ou um arquivo novo com o mesmo número de inode). Se o registro não puder ser removido, o inode lembra disso e a exclusão do arquivo o remove. Se o arquivo virar órfão de apagar no meio, o registro "apagar" substitui o de truncar.
- **Montagem:** a montagem de gravação percorre a lista e conclui cada operação. Um registro "apagar" cujo inode ainda tem links, um registro de inode livre, de inode de sistema, de "truncar" num diretório ou de operação desconhecida é descartado com aviso, sem tocar no inode; um registro "apagar" de diretório sem links apaga o diretório como o de um arquivo. A desmontagem repete a passada se não restar nenhum inode em uso na memória. Montagem só de leitura não toca na lista.
- **Conferência:** um registro "apagar" cujo inode tem `nlink != 0`, ou um registro "truncar" num inode que não é arquivo, é problema. Um arquivo ou diretório sem links e com registro não é problema.

### Camada de inodes em memória e dados do arquivo

Fica em `core/vibefs_inode.[ch]` e `core/vibefs_file.c`, sem depender do sistema operacional; o VFS (e os diretórios) usam só essa interface.

**Inode em memória (`vibefs_ic`).** Uma tabela por montagem (hash por número de inode) guarda uma cópia do inode por número, com contagem de referências. `vibefs_ic_get` lê pelo cache, confere o inode (checksum, número, modo, formato, tamanho, contagens) e recusa: modo 0 (`ENOENT`, inode livre), inode de sistema (`EPERM`), número fora da região ou do grupo (`EINVAL`) e inode danificado (`EBADMSG`). `vibefs_ic_get_gen` devolve `ESTALE` se a geração difere ou se o arquivo não tem mais links (identificador NFS velho). Duas threads pedindo o mesmo inode esperam a mesma leitura. A última `vibefs_ic_put` de um inode com `nlink == 0` apaga o arquivo (dados, inode, registro de órfão); nos demais casos grava o inode se estiver sujo e libera a cópia. A última referência só é solta na mesma seção sob `ix_lock` que decide o destino do inode (apagar, liberar ou manter sujo), de modo que duas threads que pegam e soltam o mesmo inode nunca liberam a mesma cópia duas vezes. Um inode que não pôde ser gravado (erro de E/S) fica sujo na memória e a próxima `vibefs_mount_sync` (via `vibefs_ictx_flush`) tenta de novo. Montagem só de leitura recusa toda alteração com `EROFS`. `vibefs_ic_create` põe a cópia na tabela, ainda "em leitura", antes de tornar o inode novo visível no cache (e espera a saída de uma cópia em liberação do mesmo número, o arquivo que o tinha); uma thread que pede o número nesse intervalo (um identificador velho) espera a criação terminar em vez de ler a sua própria cópia do inode novo, cuja última liberação o apagaria (um inode criado com `nlink` 0 que outra thread acabou de pegar e soltar). Se a gravação do inode novo falha, ele volta ao alocador por `vibefs_alloc_abandon_inode`, sem tocar o bloco (o bloco ilegível não permitiria regravá-lo e o bit do grupo ficaria perdido). Uma montagem só de leitura que solta a última referência de um inode com `nlink == 0` não apaga nem grava nada: o inode só sai da memória, e o `vibefs_check` e a próxima montagem de escrita cuidam dele; uma referência solta quando ainda há outras registra o órfão uma única vez.

**Atributos.** `vibefs_ic_setattr` altera só o que a máscara pede, valida tudo antes (modo e tipo, flags conhecidas, `SYSTEM` não pode ser ligada, nanossegundos menores que 10^9, `rdev` só em dispositivos) e atualiza o ctime. A versão e o checksum são do cache na gravação, e a versão nunca diminui. Leitura não muda atime; quem chama usa `vibefs_ic_touch` conforme a política de montagem. A aplicação de permissões, de `imutável` e de `só-acréscimo` é do VFS, não desta camada.

**Mapeamento.** A unidade de mapeamento é o bloco de dados (4 KiB × `dpb`). Todo extent de arquivo é múltiplo dela: deslocamento, comprimento e endereço, e nenhum atravessa o fim de uma região. Os quatro formatos:

| Formato | Quando |
| --- | --- |
| Inline | Até 320 bytes; i_blocks = 0 |
| Extents no inode | Até 13 extents |
| Árvore de extents | A partir do 14º extent: a raiz fica no inode (até 19 ponteiros) e as folhas são blocos |
| Buraco | Sem extent: lê zeros; um arquivo só de buraco usa o formato de extents com 0 extents |

- **Conversões.** Inline → extents quando o arquivo passa de 320 bytes (ou cresce por truncamento, que cria buraco), e extents → inline quando o arquivo encolhe até 320 bytes ou menos (os bytes voltam para o inode e o bloco é liberado). Extents → árvore ao inserir o 14º. Árvore → extents quando restam no máximo 10 extents numa só folha, ou a árvore fica vazia. A folga entre 10 e 13 evita ir e voltar a cada operação. A conversão para árvore que falta espaço é desfeita: o mapa fica como estava.
- **Invariante.** Os bytes além do fim do arquivo, dentro de um bloco de dados gravado, são zero. Por isso a primeira gravação num buraco ou num extent "não escrito" completa o resto da unidade com zeros, e diminuir o arquivo zera o resto da unidade em que o novo fim cai. Um extent gravado inteiramente além do fim do arquivo é problema para a conferência; extent "não escrito" além do fim é permitido (`FALLOC_KEEP_SIZE`).
- **Gravação e leitura por faixa.** Os dados vão direto aos dispositivos, de 4 KiB em 4 KiB (o cache de dados é do SO). Leitura lê buraco e "não escrito" como zeros e devolve o que leu até o erro. Gravação aloca primeiro (blocos inteiros alinhados, perto do bloco anterior do arquivo, juntando com o vizinho quando contíguo), grava os dados, e só então grava o mapa e o inode; faltando espaço ou dando erro antes disso, o mapa não muda (insere antes de substituir). Uma gravação que falha no meio de um pedido grande devolve o que já foi gravado (`done`) sem erro; só a primeira falha devolve erro. Tamanho e deslocamento acima de `INT64_MAX` dão `EFBIG`, e a soma é conferida contra o estouro de 64 bits.
- **Truncar e `fallocate`.** Diminuir libera os blocos pelo alocador com liberação adiada, depois que o inode já foi gravado com o mapa novo; aumentar só cria buraco. `fallocate` aloca extents "não escritos", aumenta o tamanho (a não ser com `VIBEFS_FALLOC_KEEP_SIZE`) e não regrava o que já está gravado.
- **Furar buraco** (`VIBEFS_FALLOC_PUNCH_HOLE`). O trecho passa a ler zeros e o tamanho não muda. Os blocos de dados inteiros saem do mapa (um extent que passa do trecho é dividido; o pedaço novo entra antes de o antigo mudar, para um `ENOSPC` não estragar o mapa) e são liberados como no truncar. As pontas parciais são zeradas no próprio bloco. Num arquivo inline, só se zeram bytes. Se o trecho chega ao fim do arquivo, o último bloco de dados sai inteiro. Só-acréscimo e imutável recusam com `EPERM`; quem não é superusuário perde `setuid` e `setgid`. Zerar e colapsar (`ZERO_RANGE`, `COLLAPSE_RANGE`) não existem.
- **TRIM** (R18). Com a opção de montagem `discard`, o alocador avisa o disco de cada trecho liberado **depois** que a transação que o liberou está no disco e **antes** de ele poder ser alocado de novo, de modo que nunca se descarta dado em uso. Blocos alocados e liberados antes de qualquer commit não são descartados. `vibefsctl trim` descarta todo o espaço livre (montado, pelo canal do daemon no Linux; desmontado, com todos os discos, nos dois sistemas). Uma falha de TRIM só desliga o `discard` até a próxima montagem, com um aviso. No NetBSD o módulo usa `VOP_FDISCARD` no disco; no modo usuário, `BLKDISCARD`, `fdiscard` ou furar o arquivo de imagem. Montado no NetBSD, o pedido vai pelo canal do módulo; o `vnd` não implementa descarte e o comando responde que não é suportado.
- **`i_blocks`.** Conta os blocos de 4 KiB dos extents e dos nós da árvore de extents; é conferido por `vibefs_check`.

**Travas.** Ordem total: `ix_nslock` (trava de nomes, só usada pelos diretórios) → `ic_io` (trava de leitura e escrita do arquivo: compartilhada para ler, exclusiva para gravar, truncar e `fallocate`) → `ic_lock` (mutex dos campos do inode, solto durante a E/S dos dados) → trava da lista de órfãos → alocador (soma → região → pendências) → cache. A trava da tabela (`ix_lock`) é pega depois de `ic_lock` e nunca é segurada com outra. Gravações simultâneas em arquivos diferentes não se bloqueiam; num mesmo arquivo são serializadas (gravações compartilhadas do CIO ficam para depois).

**Liberação e ordem no disco.** Blocos de dados e nós de árvore removidos só voltam ao alocador depois que o inode (e a árvore) que deixaram de apontá-los foi entregue ao cache; se essa gravação no cache falha, os blocos ficam sem dono até a próxima conferência (aviso no registro) em vez de serem reutilizados.

**Alteração atômica e acréscimo.** `vibefs_ic_modify` chama uma função com o inode travado (`ic_lock`), que vê os atributos atuais e devolve o que mudar (máscara, e máscara 0 para nada, nem ctime); assim a camada de operações decide permissões e grava o resultado sem que outra thread mude o inode no meio. `vibefs_ic_append` escreve no fim do arquivo: lê o tamanho sob `ic_io` e `ic_lock`, de modo que acréscimos concorrentes nunca se sobrepõem, e dá `EFBIG` se passaria de 2^63-1. Os dois dão `EROFS` em montagem só leitura.

## Árvore B+ genérica

Uma só implementação serve a todas as estruturas indexadas.

| Uso | Chave | Valor |
| --- | --- | --- |
| Extents de um arquivo | Deslocamento no arquivo | Extent |
| Entradas de diretório | Hash do nome + sequência | Entrada |
| Grupos de inodes de uma região | Início do grupo | Máscara de livres |
| Tabela de subvolumes | ID do subvolume | Descrição do subvolume |
| Lista de órfãos | Número do inode | Estado da operação pendente |
| Atributos estendidos (futuro) | Hash do nome | Valor |

### Cabeçalho comum de metadados (64 bytes)

Todo nó de árvore começa com: magic, tipo da árvore, nível, checksum CRC32C, `fs_id`, endereço próprio, dono (inode a que a árvore pertence) e versão. Com isso, qualquer bloco lido é conferido: se está corrompido, se foi gravado no lugar errado, se é de outro sistema de arquivos ou se pertence a outra árvore.

O `fs_id` gravado nos blocos é o `meta_uuid` do superbloco, que nunca muda. Assim, trocar a identidade do sistema de arquivos com `vibefsctl recreate` não exige regravar metadados, como no XFS.

### Regras

- Nós de 4 KiB. Folhas com registros de tamanho variável; nós internos com chave de 8 bytes e ponteiro de 8 bytes, cerca de 250 filhos por nó.
- A raiz pode morar nos 320 bytes do inode, com até 19 ponteiros. Quando precisaria de um 20º, os ponteiros descem inteiros para um bloco novo e a raiz no inode fica com um só ponteiro, um nível acima. Quando esse único filho volta a caber no inode, os ponteiros sobem e o bloco é liberado. A árvore de grupos de inodes tem a raiz num bloco, cujo endereço fica no cabeçalho da região.
- Árvore vazia: raiz no inode com nível 1 e nenhum ponteiro; raiz em bloco com endereço 0. Não existe nó vazio.
- Altura máxima 8. Uma inserção que exigiria um nono nível falha com falta de espaço.
- A chave de cada ponteiro é sempre a menor chave da subárvore. As folhas são gravadas compactas: itens a partir do offset 64 e registros do fim do bloco para trás, sem buracos.
- Divisão: ao meio, por bytes nas folhas e por ponteiros nos nós internos. A exceção é a inserção depois da última chave da árvore, que deixa o nó antigo cheio e começa um nó novo, para que gravações em ordem crescente encham os nós.
- Remoção: um nó abaixo de 1/4 de ocupação (bytes nas folhas, ponteiros nos nós internos) se funde com um vizinho se os dois couberem num nó; senão, os dois dividem o conteúdo igualmente. O limite de 1/4 é política: a conferência não o cobra.
- Tabelas que são vetores simples (mapa de regiões, dispositivos, nós, logs, batimento) não usam a árvore: são arquivos de sistema indexados diretamente.

### Gravação

- **Blocos:** a árvore não conhece o cache nem o alocador. Lê, grava, aloca (com uma sugestão de posição) e libera blocos de 4 KiB por uma interface; o cache e o alocador a implementam, e os testes usam uma implementação em memória.
- **Cabeçalho:** a árvore preenche os campos do cabeçalho de cada nó (endereço próprio, dono, tipo, nível) e mantém a versão que leu. Quem grava no disco, o cache, aumenta a versão e sela com o checksum. Por isso a árvore confere os nós que relê sem o checksum.
- **Espaço:** os blocos de que uma operação precisa são alocados antes de qualquer mudança; faltar espaço não deixa a árvore pela metade.
- **Operações:** inserir (recusa chave repetida), substituir um registro (inclusive por outro de tamanho diferente), remover, buscar a chave exata ou o maior registro com chave menor ou igual, e percorrer.
- **Percurso:** não há cursores abertos. O percurso começa numa chave e chama uma função para cada registro, em ordem, até ela pedir para parar; o `readdir` retoma pelo cookie, que é a chave.
- **Travas:** quem chama segura a trava do dono da árvore (inode ou região) durante toda a operação. Na fase 1, sem journal, não há atomicidade entre operações, e um erro de E/S no meio de uma operação pode deixar a árvore inconsistente.

## Diretórios

### Chave de cada entrada (64 bits)

| Bits | Conteúdo |
| --- | --- |
| 63 | Sempre 0, para caber positivo num `off_t` |
| 62 a 16 | Hash do nome (47 bits) |
| 15 a 0 | Sequência de colisão (16 bits) |

- Nomes diferentes com o mesmo hash recebem sequências 0, 1, 2… A busca calcula o hash e compara os nomes byte a byte só dentro dele (R13).
- A chave é o próprio cookie de `readdir`, `telldir` e NFS. Ela nunca muda, nem quando a árvore se divide, o que dá o `readdir` estável do R06.
- **Hash:** SipHash-2-4 com semente aleatória de 128 bits gerada no `newfs` e gravada no superbloco. Impede que alguém fabrique nomes com o mesmo hash para degradar um diretório. Função e semente nunca mudam, porque os cookies dependem delas.

### Entrada

| Campo | Bytes |
| --- | --- |
| Chave | 8 |
| Número do inode | 8 |
| Tipo (`d_type`) | 1 |
| Tamanho do nome | 1 |
| Nome | até 255 |

O tipo vai na entrada para que `ls` e `find` não precisem abrir cada inode.

### Formatos

- **Inline:** as entradas (chave, entrada, nome) ocupam os 312 bytes de `id_data` do inode: cada uma gasta 18 bytes mais o nome, então cabem 12 entradas de 8 bytes de nome, ou uma só de 255. A contagem (`id_count`) e os bytes usados (`id_used`) ficam na frente; o que passa de `id_used` é zero.
- **Árvore B+:** folhas de 4 KiB com 100 a 150 entradas. Um milhão de entradas dá profundidade 3.
- **Conversões.** Inline → árvore quando a entrada nova não cabe: o diretório vira uma folha com tudo o que tinha mais a entrada nova, tudo ou nada (se falta espaço ou há erro de E/S, o inode volta ao que era e o bloco novo é devolvido). Árvore → inline quando, depois de remover, sobra uma só folha cujas entradas ocupariam no máximo 160 bytes inline (7 entradas de 8 bytes de nome já não voltam, 6 voltam), ou quando a árvore fica vazia; a folga entre 160 e 312 evita converter de ida e volta a cada operação. Não conseguir voltar para inline não é erro: a árvore continua certa.
- **Tamanho e blocos.** `i_size` de diretório é sempre 0 (o VFS sintetiza o que `stat` mostra); `i_blocks` conta os nós da árvore (0 no inline). `vibefs_check` confere os dois.

### `.` e `..`

Não são gravados. `.` é implícito; `..` vem do campo "inode pai", exato para diretórios. Um `rename` de diretório para outro pai atualiza o campo (na fase 1, sem journal, como último passo da operação). O diretório raiz é o próprio pai; `i_parent` de um arquivo é o diretório em que foi criado e não é mantido (só vale para diretórios).

### Camada de diretórios (`core/vibefs_dir.[ch]`)

Independente do sistema operacional, em cima da camada de inodes. As operações são `lookup`, `create` (arquivo, diretório, dispositivo, FIFO, socket), `symlink`, `link`, `unlink`, `rmdir`, `rename` e `readdir`, mais `vibefs_dir_root` (raiz de um subvolume, lida da tabela de subvolumes). A camada não confere permissões: isso é do VFS.

- **Nomes.** De 1 a 255 bytes, sem `/` nem NUL, com o tamanho dado (não terminam em NUL): vazio ou com `/` ou NUL é `EINVAL`, acima de 255 é `ENAMETOOLONG`. `.` e `..` nunca são criados nem movidos (`EEXIST` ao criar, `EISDIR` em `unlink`, `EINVAL` em `rmdir .` e em `rename`, `ENOTEMPTY` em `rmdir ..`). Os bytes do nome são opacos: não há maiúsculas e minúsculas nem normalização.
- **Colisão de hash.** A chave é `hash47 << 16 | sequência`. Ao criar, a camada varre o grupo de chaves do hash, vê se o nome já existe (`EEXIST`) e dá a menor sequência livre do grupo, de modo que sequências de entradas removidas são reaproveitadas. Se as 65536 sequências do grupo estão em uso, a criação dá `ENOSPC` (e nada muda). Para testar colisões o código aceita trocar a função de hash e o limite de sequência numa `struct vibefs_fs` (`fs_dirhash_test`, `fs_dirseq_max_test`); o `vibefs_check` usa a mesma função.
- **Criação.** Cria o inode (arquivo, link ou diretório; um diretório vai para a região com mais espaço livre, o resto perto do pai), com `nlink` 1 (2 para diretório), `i_parent` e `subvol_id` do pai; depois o nome; um diretório novo soma 1 ao `nlink` do pai. `EMLINK` se o pai de um diretório novo já está no máximo de `nlink`.
- **Link simbólico.** O alvo (1 a 4095 bytes: `EINVAL` se vazio, `ENAMETOOLONG` acima) é o conteúdo do arquivo: inline até 320 bytes, extents acima disso; lê-se com `vibefs_ic_read`. Vale o limite do VFS dos dois SOs (4096 com o NUL).
- **`link`.** `EPERM` em diretório, `ENOENT` se o arquivo já não tem links (aberto e apagado), `EMLINK` no máximo de `nlink`, `EXDEV` entre subvolumes. O contador sobe antes de o nome entrar, para que uma queda no meio deixe o contador alto demais, e não baixo.
- **`unlink` e `rmdir`.** Tiram o nome primeiro e depois baixam o contador (o do diretório vai a 0 e o pai perde 1). O arquivo ou diretório com mais referências em memória fica como órfão (acima) e some na última `vibefs_ic_put`. `unlink` de diretório é `EISDIR`; `rmdir` de arquivo é `ENOTDIR`, de diretório com entradas `ENOTEMPTY`.
- **`rename`.** Segue o POSIX: um diretório só substitui um diretório vazio (`ENOTEMPTY`, `ENOTDIR`) e qualquer outra coisa só substitui um não diretório (`EISDIR`); dois nomes do mesmo arquivo, ou o mesmo nome, não fazem nada (nem mudam tempos); mover um diretório para dentro de si ou abaixo de si é `EINVAL`, conferido subindo `i_parent` a partir do diretório de destino (que nunca é cíclico, porque as renomeações de diretório são serializadas pela trava de nomes). O nome novo entra antes de o velho sair, então uma falha nunca perde o arquivo; depois ajustam-se `nlink` dos dois pais (diretório que muda de pai), `i_parent` e os tempos. O alvo substituído perde um link (um diretório vazio vai a 0).
- **Tempos.** Criar, remover ou renomear um nome muda `mtime` e `ctime` do diretório; o arquivo muda `ctime` quando seu `nlink` muda (e em `rename`); o criado tem os quatro tempos iguais à hora da criação.
- **`readdir`.** `vibefs_dir_read(dir, cookie, fn, arg, &eof)` entrega as entradas com cookie maior que o dado, em ordem de cookie, até `fn` devolver não zero (aquela entrada não é consumida) ou acabar (`eof`). `.` tem cookie 1, `..` tem 2 e as demais, a chave (a partir de 65536); cookie 0 começa. Como a chave nunca muda, um cookie continua bom depois de inserções e remoções: uma entrada nova com cookie abaixo do dado não aparece e uma removida não é entregue. A leitura lê um lote de 32 entradas com a trava de nomes compartilhada e chama `fn` sem trava nenhuma, então `fn` pode chamar outras operações.
- **Raiz e subvolumes.** `vibefs_dir_root` devolve a raiz do subvolume; um inode criado herda o `subvol_id` do diretório, e `link`/`rename` entre subvolumes dão `EXDEV`. Subvolumes além do 0 ainda não são criados nesta fase.

**Ordem dos passos e atomicidade.** Sem journal nada é atômico contra uma queda, mas uma operação que falha (sem espaço, erro de E/S) antes de mudar algo não deixa rastro, e uma que falha no meio desfaz o que fez, sem perder inode nem bloco e sem deixar entrada para um arquivo que não existe. Por isso os passos são ordenados de modo que o último a ser desfeito seja o mais barato: primeiro o arquivo é criado, depois entra o nome, e só então contadores e tempos mudam; ao remover, o nome sai antes de o contador baixar. A árvore é alterada no lugar, então o desfazer é a operação inversa (remove o que entrou, recoloca o que saiu); a conversão inline → árvore guarda o inode e devolve os nós novos se falha. Nós que uma remoção deixa de usar ficam retidos até o inode do diretório ser gravado (como nos arquivos), e a contagem em `i_blocks` desce antes dessa gravação, para o disco receber o valor novo. Um inode que não pôde ser gravado depois de a entrada mudar continua alterado e sujo na memória e é gravado pela próxima sincronização; o erro é devolvido do mesmo jeito (só `create`, `symlink` e `link` tiram o nome de volta nesse caso). Desfazer um passo também é uma mudança e pode falhar (um nó da árvore que saiu do cache e não se lê de volta, falta de memória): nesse caso o passo fica valendo, com as contagens certas, e o erro é registrado no log e a operação devolve o erro que a fez desfazer. Um arquivo criado continua com o nome que entrou, uma ligação continua feita (a contagem do arquivo já subiu), e um `rename` que não consegue tirar o nome novo deixa os dois nomes, com o arquivo com uma ligação a mais e o que o nome novo substituiu com uma a menos, para que nada que tenha nome seja liberado; um diretório movido assim fica com dois nomes e o `vibefsdebug check` o aponta. Para os testes, o contexto de inodes aceita falhas injetadas por passo (cada mudança de diretório ou de inode de arquivo é um passo): falha antes de mudar, ou na gravação do inode. Um inode que o alocador entregou e cuja gravação falhou volta pelo alocador sem tocar o bloco (`vibefs_alloc_abandon_inode`).

**Travas.** Uma trava de leitura e escrita por montagem, `ix_nslock`, a mais externa da camada: `lookup` e `readdir` a pegam compartilhada, toda operação que muda diretório a pega exclusiva e por isso nunca encontra outra. Ordem total: `ix_nslock` → `ic_io` → `ic_lock` → lista de órfãos → alocador (soma → região → pendências) → cache; `ix_lock` é pega depois de `ic_lock` e nunca com outra. Uma operação pega `ic_lock` de um inode de cada vez e nunca segura os de dois. Operações de dados em arquivos (ler, gravar, truncar) não pegam a trava de nomes. Uma trava por diretório fica para a fase 3.

**Guardas das remoções e da troca de nome.** `vibefs_dir_unlink_g`, `vibefs_dir_rmdir_g` e `vibefs_dir_rename_g` recebem uma função de guarda que roda sob `ix_nslock`, depois de achar o nome e conferir os tipos (`EISDIR`, `ENOTDIR`) e antes da conferência de diretório vazio, de ciclo e de tipos do `rename`. A camada de operações usa a guarda para as permissões, as flags e o bit sticky do arquivo que de fato sai ou é substituído; uma guarda que devolve erro cancela a operação sem mudar nada. `vibefs_dir_unlink`, `vibefs_dir_rmdir` e `vibefs_dir_rename` são as mesmas funções com guarda nula.

### Contrapartidas e fase 3

- O `readdir` devolve as entradas na ordem do hash. Num diretório enorme, `ls -l` lê inodes em ordem aleatória; a mitigação é alocar os inodes de um diretório nos mesmos grupos.
- O hash espalha as inserções por igual entre as folhas. Com uma trava por folha, servidores criando arquivos no mesmo diretório quase nunca disputam o mesmo bloco.

## Subvolumes

Sem cópia-na-escrita nem snapshots, um subvolume é uma árvore de diretórios independente dentro do mesmo sistema de arquivos. Ele compartilha o espaço livre com os outros e pode ser montado sozinho, como um fileset do GPFS.

- **Tabela de subvolumes:** árvore B+ indexada pelo ID. Cada entrada guarda nome, inode raiz, estado (ativo ou apagando), contadores de espaço e inodes usados, e propriedades: ponto de montagem sugerido e opções padrão de montagem.
- **Subvolume 0** é a raiz de sempre. Um sistema de arquivos sem subvolumes criados é só o subvolume 0.
- **Cada inode carrega `subvol_id`.** Link físico e `rename` entre subvolumes são recusados com `EXDEV`, como entre dois sistemas de arquivos. É essa regra que garante a independência.
- **Números de inode são únicos no sistema de arquivos inteiro;** os identificadores NFS seguem funcionando.
- **Montagem:** `mount -t vibefs -o subvol=home /dev/wd1 /home`. Cada montagem tem seu `st_dev`, então `find -xdev`, `du -x` e rsync tratam cada subvolume como um sistema de arquivos separado.
- **Remoção** de um subvolume inteiro acontece em segundo plano, em transações pequenas, retomada depois de uma queda.
- **Flag `SUBVOL`** (ro\_compat): driver antigo só monta como somente leitura.
- **Como está implementado (fase 2).** `core/vibefs_subvol.c`. Criar: acha o próximo ID (maior + 1), faz a raiz (diretório com `i_parent` igual a si mesmo, `nlink` 2, `i_subvol` = ID), insere o registro na tabela e liga `RO_COMPAT_SUBVOL` nos rótulos (`vibefs_mount_need_ro_compat`); nome de 1 a 64 bytes em `[A-Za-z0-9._-]`, `EEXIST` se já existe (também "root"). Apagar: marca o registro `DELETING` (some de `find` e de `vibefs_dir_root`, que só abre subvolume ativo), esvazia a árvore com as operações comuns da camada de nomes (uma transação por entrada, sem recursão: pilha explícita de diretórios), depois zera o `nlink` da raiz (o inode sai quando a última referência cai) e apaga o registro. Uma queda no meio deixa uma árvore só menor e o registro `DELETING`; a próxima montagem para leitura e escrita termina o serviço (`vibefs_subvol_purge`, chamado em `vibefs_vfs_mount`). O subvolume montado não pode ser apagado (`EBUSY`) nem o 0 (`EINVAL`). Os IDs não são reaproveitados enquanto houver um maior. Pelo canal de controle: verbos `SVCREATE`, `SVDELETE`, `SVLIST`; `vibefsctl subvol create|delete|list MONTAGEM [nome]`; `mount_vibefs -o subvol=NOME|N` (FUSE e NetBSD nativo: `mount_vibefs -o subvol=NOME`; no nativo o nome vai em `va_subvol_name` dos argumentos, versão 2, e o núcleo o resolve). `test_subvol` cobre criar, listar, `EXDEV`, apagar com árvore grande, espaço devolvido, retomada de remoção interrompida, com e sem journal.
- **Fase 3:** subvolumes são a forma natural de dividir o trabalho entre servidores; cada um pode ter preferência de regiões.

### Escopo da primeira implementação (fase 2)

- Um subvolume montado por disco de cada vez em cada máquina. Montar vários ao mesmo tempo exige compartilhar uma instância (journal, cache, alocador) entre pontos de montagem; o formato já permite, mas fica para depois.
- Subvolumes só aparecem na tabela e são acessados montando. Pendurá-los num diretório de outro subvolume (junções) fica para depois.

## Vários discos, redimensionamento e importação

### Aumentar (montado ou não)

`vibefsctl grow` põe mais espaço no sistema de arquivos, de dois jeitos que podem vir juntos no mesmo comando: **disco novo** (`-a DISCO`) e **disco que cresceu** (LUN ampliada, ver abaixo). O trabalho está no núcleo (`core/vibefs_ctl.c`, portátil), o mesmo para os dois modos:

- **Montado:** `vibefsctl grow /mnt [-a DISCO]...`. O daemon que serve a montagem faz o trabalho, pelo canal de controle (adiante); alocador e mapa de regiões em memória são atualizados sem desmontar, e quem escreve no sistema de arquivos não percebe nada além de uma pausa curta nas regiões novas.
- **Desmontado:** `vibefsctl grow DISCO... [-a DISCO]...`, com todos os discos do sistema de arquivos. A ferramenta monta os discos em espaço de usuário com o mesmo núcleo, cresce e desmonta. A montagem regrava os rótulos (sujo, depois limpo), então até uma recusa depois da montagem, ou `-N`, mexe na geração dos rótulos e em mais nada. `-U` deixa terminar um grow interrompido cujo estado ficou sujo.
- **`-N`** mostra o plano (discos novos, discos que cresceram, regiões e bytes acrescentados) e não grava. **`-f`** deixa tomar um disco novo que tem outra coisa gravada.
- **Ordem das escritas** (a segurança na fase 1 vem dela; na fase 2 a operação vira uma transação do journal). Cada passo termina com flush antes do seguinte, e até o passo 5 o sistema que um outro montador ou uma queda encontra é o antigo:
  1. GPT dos discos que cresceram (cópia de reserva para o novo fim, entrada maior; zera a cópia de reserva antiga);
  2. GPT dos discos novos;
  3. cabeçalho e mapa de bits de cada região nova e a faixa nova da cópia dos metadados críticos (R31), que passa a caber no mapa e na tabela maiores;
  4. a topologia em memória (mapa de regiões, discos), sob o rwlock `fs_topo`, que é folha na ordem de travas;
  5. rótulo de cada disco novo;
  6. blocos do mapa de regiões e da tabela de dispositivos, nas duas cópias, por `vibefs_crit_install`;
  7. rótulos de todos os discos, primário em todos, flush, reserva em todos, flush (lista de membros e novo tamanho de partição);
  8. o alocador passa a ver as regiões novas e a faixa antiga é liberada (sem flush; uma parada aí deixa esses blocos sem dono, e o `vibefs_check` diz quais, sem outro dano).
  
  Uma queda entre dois passos deixa um sistema que monta, confere (`vibefs_check`) e aceita repetir o comando: o disco novo que sobrou de uma tentativa do mesmo sistema de arquivos (rótulo, GPT e regiões dele) é reconhecido e refeito sem `-f`.
- **Erro com a montagem viva** (passo 5, 6 ou 7): o comando desfaz o que pôs em memória e em disco, para que nada que o disco não tenha apareça no próximo rótulo e para que repetir o comando planeje do estado de antes: a topologia em memória volta ao que era, o mapa de regiões e a tabela de dispositivos gravados voltam sem as entradas novas (e com o tamanho antigo dos discos que cresceram), e a segunda cópia dos metadados críticos é refeita. Se esse desfazer também falha, o erro é registrado e o próximo grow sobrescreve o que sobrou. Uma LUN que cresceu e já teve a cópia de reserva do GPT movida continua com o GPT novo (é válido para os dois tamanhos). Falta de memória no passo 8 não desfaz nada: o alocador é o único que não viu as regiões novas, a faixa antiga já foi liberada, a mensagem diz isso e o mesmo comando, repetido, termina o trabalho. Se a liberação da faixa antiga não achar memória, o `vibefs_alloc_free` registra os blocos como vazados e a desmontagem deixa o sistema sujo para o próximo `vibefs_check`.
- **Ordem de travas:** `mnt_grow_lock` (só um grow por vez, mais externa), `mnt_label_lock`, `fs_topo`, `cr_lock` (metadados críticos) e, dentro do alocador, `a_topo_lock` dentro de `a_sum_lock`; as travas de soma, região, pendência e cache vêm depois, como antes.
- **Recusas** (nada é gravado): disco sem espaço para uma região com 64 blocos de dados; setor diferente do sistema; disco novo que já é membro ou dado duas vezes (por caminho e por arquivo); disco novo que não está em branco (rótulo de outro sistema de arquivos Vibe FS, tabela de partições ou dados), a menos que seja a sobra de um grow interrompido deste mesmo sistema ou que se dê `-f`, que o sobrescreve; sistema montado só leitura, ou que falhou em execução (o VFS passou a só leitura depois de um erro de disco: o grow montado é recusado, e o comando só é aceito de novo depois de desmontar e montar); mapa de regiões cheio. O mapa tem teto de 126 regiões nesta versão (cabe no inode de sistema, até 14 extents, na região 0); acima disso o espaço que sobra fica sem uso e o plano avisa (`capped`).
- Um disco membro sem GPT (partição, LV) que cresceu não tem cópia de reserva do GPT a mover: o passo 1 regrava os rótulos dele com o tamanho novo (reserva no novo fim antes do primário) e zera a reserva antiga (ver "Partições e LVs"). Disco novo que é partição ou LV entra sem GPT, e o passo 2 só apaga o que um uso anterior deixou.

### Canal de controle do daemon FUSE

O `vibefsctl` fala com o daemon da montagem por um **socket Unix por montagem**, escolha registrada aqui: o daemon já é um processo de usuário com o sistema de arquivos aberto, o socket não depende de ioctl nem de módulo, e o NetBSD terá o ioctl no ponto de montagem (ver "Camada de operações"), com o mesmo protocolo de verbos.

- **Onde:** `mount_vibefs` cria, depois de a montagem ficar pronta, o socket em `$XDG_RUNTIME_DIR/vibefs/` (ou `/tmp/vibefs-UID/`), (para o root, `/run/vibefs`), com o nome derivado do caminho real do ponto de montagem (um hash), de modo 0600, e diretório 0700 do próprio usuário (um diretório de outro dono ou aberto é recusado). `-o ctl=CAMINHO` escolhe outro caminho absoluto (falha ao criar é erro); `-o noctl` desliga. Sem opção, falha ao criar o socket é só um aviso e a montagem segue.
- **Quem pode falar:** só o mesmo usuário que montou (`SO_PEERCRED`/`getpeereid`) e o root. O diretório do socket tem de ser um diretório do próprio usuário, sem permissão para grupo e outros; um socket cujo diretório é de outro dono, não é diretório ou tem modo aberto é recusado. O caminho do socket de um ponto de montagem é achado por `vibefsctl grow /mnt`; `-s SOCKET` nomeia outro.
- **Protocolo:** quadros de tamanho (4 bytes, big endian, no máximo 64 KiB) e campos de texto terminados em NUL; uma requisição e uma resposta por conexão. Verbos: `INFO` (nome, `fs_uuid`, discos, regiões, só leitura), `USAGE` (o espaço de cada disco, ver "Espaço por disco") e `GROW` (flags, depois os caminhos dos discos a acrescentar, absolutos). A resposta é `OK` com os campos do resultado, ou `ERR`, o `errno` e a mensagem. Uma conexão sem requisição completa em 10 s é largada. Requisição malformada recebe `ERR`; tamanho acima do limite fecha a conexão.
- **O daemon abre os discos novos** (com o mesmo setor da montagem), recusa caminho relativo, caminho repetido e o mesmo arquivo por dois nomes, e chama `vibefs_mount_grow`. O daemon aceita até `VIBEFS_CTL_MAXDEVS` (64) discos por comando e o mesmo número de discos que a montagem adotou, somados ao longo da vida do daemon (só contam os que viraram membros; um comando recusado não gasta a conta); passou disso, `ERR`. Os discos que viraram membros ficam abertos até depois da desmontagem (`vibefs_ctlsrv_destroy`); os que a operação não adotou são fechados na hora.
- **Ciclo de vida:** o socket sai na desmontagem; um socket que sobrou de um daemon que morreu é reconhecido (ninguém atende) e substituído, e um segundo daemon sobre um socket vivo é recusado (`EADDRINUSE`). Na desmontagem, um grow em andamento termina antes.

### Espaço por disco (`vibefsctl usage`)

`vibefsctl usage` mostra, por disco e no total, o tamanho, o usado e o disponível, e o total é o mesmo número do `df`: **pergunta-se ao kernel**, não aos discos. Os cabeçalhos de região de um sistema montado estão sendo gravados e dão leitura rasgada (falha de soma), e só refletem a última gravação; o alocador em memória é a verdade.

- **Montado** (passa-se o ponto de montagem; os discos não precisam ser nomeados): pelo socket do daemon (verbo `USAGE`; `-s SOCKET` quando a montagem é de outro usuário), e no NetBSD com o módulo nativo, por `sysctl vfs.vibefs.usage` (o chamador escreve o `f_fsidx` da montagem, o `statvfs(2)`, e lê uma `struct vibefs_vusage`; o módulo percorre a lista de montagens com a montagem ocupada). Os dois chamam `vibefs_mount_usage`, que toma o `mnt_grow_lock` (o mesmo que um remount e um grow seguram ao trocar alocador, modo e tabelas) e usa as mesmas fontes do `statvfs`.
- **O que se mostra.** `total` é a soma das regiões ativas; usado é `total - livre`, como o `df`; **disponível** é o livre menos a reserva (ver "Política do alocador"), 0 num disco cheio. A reserva nunca aparece como disponível. Por disco, a reserva sai de cada disco em proporção ao livre que ele tem, de modo que os discos somam o disponível do total. O percentual é o do `df` (usado sobre usado mais disponível, para cima): 100% quando cheio.
- **Desmontado** (passam-se os discos, ou só um deles: o rótulo de cada disco lista os membros, por identidade e não por caminho, e os outros são procurados nos discos da máquina; sem achar todos, pede-se os nomes): lê os cabeçalhos das regiões (exato, ninguém grava) e tira a mesma reserva, calculada do tamanho (`vibefs_alloc_reserve_for`). Também é o que se faz, com a ressalva do instante do último `sync`, para uma montagem do NetBSD por puffs, que não tem canal.
- No NetBSD o `df` desconta `f_bresvd` do livre: o módulo põe `f_bresvd = bfree - bavail`, senão o `df` não descontaria a reserva.

### Crescer um disco (LUN ampliada)

Caso típico de storage externo: a LUN passa de 10 TB para 15 TB com o sistema de arquivos em uso.

1. Ampliar a LUN no storage, e o sistema operacional reconhecer o tamanho novo do disco (rescan no Linux; no NetBSD 11, a conferir). Uma imagem em arquivo cresce com `truncate`.
2. Rodar `vibefsctl grow /mnt` (ou com os discos, desmontado), **sem** `-a`: ele relê o tamanho de cada disco membro (`d_refresh` da camada de dispositivos; o tamanho nunca diminui) e, para os que cresceram:
   1. move a cópia de reserva do GPT para o novo fim do disco e aumenta a entrada da partição, e zera a cópia de reserva velha;
   2. estende a última região do disco, se ela era menor que as outras (fase 2): o mapa de regiões ganha o tamanho novo e o alocador solta os bits do trecho novo e atualiza o cabeçalho; uma parada entre as duas coisas é terminada na próxima montagem (`from_header` marca a região, `vibefs_alloc_create` a carrega);
   3. cria as regiões novas, gravando só cabeçalho e mapa de bits de cada uma (cerca de 40 KiB por região; 5 TB com regiões de 1 GiB são uns 200 MB de escrita), sem zerar a área de dados;
   4. atualiza mapa de regiões, tabela de dispositivos e lista de membros nos rótulos de todos os discos, na ordem acima;
   5. grava o rótulo de reserva no novo fim da partição, para que uma varredura nunca encontre um rótulo velho.
3. O espaço fica disponível na hora. Avisar o kernel do tamanho novo da partição (`BLKPG`) fica por conta do sistema; o `vibefsctl` só vê o tamanho que o descritor aberto mostra.

A segurança vem da ordem das escritas, na seção acima. Uma queda no meio deixa o sistema como estava, ou já com o espaço novo, e basta repetir o comando.

### O que o `vibefsctl` da fase 1 não faz

Ficam para depois, registrados aqui para não se perder: acrescentar ou retirar disco de um sistema de arquivos em cluster; remover ou diminuir disco (fase 2, a seção seguinte); subvolumes; `freeze` e `thaw` (fase 2); `--single-node` do `recreate` e tudo do cluster (fase 3); avisar o kernel do tamanho novo da partição (`BLKPG`); o canal de controle do NetBSD (ioctl no ponto de montagem); `scan` automático de discos fora do Linux.

### Diminuir ou remover um disco (montado)

1. As regiões do disco que sai passam para "esvaziando" e não recebem mais nada.
2. Extents de dados e blocos de árvore B+ são copiados para outras regiões; só os ponteiros mudam.
3. Região que ficou vazia é retirada, e o número lógico dela morre.
4. Região que ainda tem grupos de inodes é movida inteira para uma vaga física em outro disco, e o mapa é atualizado. O número lógico continua o mesmo, então nenhum número de inode muda.
5. Se faltar vaga, uma região sem inodes num disco que fica é esvaziada antes e cede a vaga.
. **O disco que saiu é limpo** (decisão de 18/12/2026): depois de tirado da lista de membros nos rótulos dos que ficam, a ferramenta apaga nele os rótulos (primário e reserva) e o GPT protetor, com flush, para nenhuma ferramenta nem pessoa achar que há uma partição ou um sistema de arquivos ali. A ordem importa: primeiro os discos que ficam deixam de listá-lo, só então ele é apagado; se cair no meio, a limpeza **nunca é retomada sozinha** (uma cópia de segurança do disco feita pelo storage é idêntica a ele): quem a termina é o administrador, nomeando o disco, com `vibefsctl remove -r DISCO DISCOS...` com o sistema desmontado. Isso só apaga o que ainda é do disco removido: é recusado se o rótulo é de uma cópia congelada, de um `recreate` em andamento ou não é mais antigo que o do sistema, e se há outro sistema de arquivos na partição ou algo gravado no lugar dos rótulos. A tabela GPT só é apagada se contém apenas a partição do disco removido. Um disco removido e não apagado também pode voltar com `grow -a`, pelas mesmas regras.

Cada passo é uma sequência de transações pequenas, com o progresso gravado no mapa de regiões; depois de uma queda, a operação continua. O passo 4 é o caro; o tipo de região (só metadados ou só dados), quando existir, concentra os inodes em poucas regiões e torna esse passo raro.

**Como está implementado (fase 2).** `vibefs_mount_remove` (`core/vibefs_ctl.c`), `vibefsctl remove [-Np] [-s socket] MONTAGEM disco` (montado, pelo daemon) e `vibefsctl remove -r disco DISCO...` (desmontado). O disco é dado pelo caminho de um dos dispositivos ou por `#N`.

- A região que tem uma vaga se move **inteira** (passo 4 acima): o inode e o bloco guardam o número da região, então a cópia byte a byte não muda endereço. A que não acha vaga é esvaziada por conteúdo ("Relocação de arquivos", abaixo).
- Passos, todos sob `mnt_grow_lock`: (1) as regiões do disco passam a "esvaziando" no alocador (em memória) e um `sync`; (2) plano: toda região do disco que sai com conteúdo (a região 0 sempre; qualquer uma com bloco usado ou chunk de inodes) procura uma **vaga**, que é uma região vazia, do mesmo tamanho ou maior (a menor que couber), de outro disco, que não seja a da segunda cópia dos metadados críticos; a região 0 e as que têm dados de arquivo de sistema (journal, tabelas) escolhem primeiro, porque só se movem inteiras; as demais sem vaga serão esvaziadas por arquivo, se houver journal de 256 blocos ou mais e espaço livre nos discos que ficam; senão, `ENOSPC`, antes de gravar qualquer coisa; (3) a segunda cópia dos metadados críticos (R31), se estiver no disco que sai, vai para outra região; (4) cada região com conteúdo é copiada **com o sistema em uso**: a vaga é marcada `MOVING` no mapa (reservada, reversível), a cópia anda em pedaços de 1 MiB e toda escrita na origem vai aos dois lugares; a troca é uma gravação só, da entrada da região que se move, que assume o lugar **e o tamanho** da vaga; depois a vaga é recriada vazia no lugar que ficou para trás, com o tamanho antigo dele; (5) as regiões sem vaga são esvaziadas por arquivo; (6) com as operações paradas, a segunda cópia dos metadados críticos sai do disco se ainda estiver nele, a tabela de dispositivos e os rótulos passam o disco a `REMOVED`, e **só então** as regiões vazias dele são aposentadas no mapa; (7) rótulos (primário e reserva) e GPT do disco que saiu são zerados, com flush.
- **O número do disco não muda**: o disco removido continua na lista de membros como `REMOVED` e `sb_ndisks` não diminui; assim os índices dos outros discos, gravados em rótulos, mapa de regiões e no superbloco, ficam como estão. `vibefs_fs_open` não considera ausente um membro `REMOVED`, `vibefs_scan` não o lista, `vibefs_check` confere só que a tabela de dispositivos diz o mesmo e que nenhuma região ativa mora nele. Região `RETIRED` não tem blocos, não entra na soma nem na conferência de espaço.
- **Limites:** a região 0 e as que guardam dados de arquivo de sistema só se movem inteiras, para uma região vazia; se não houver, a menos usada dos outros discos (sem dados de sistema) é antes esvaziada por arquivo. Sem journal (ou com menos de 256 blocos), toda região com conteúdo precisa de uma vaga já vazia. A conferência de espaço antes de começar é uma estimativa: com o disco quase cheio ou muito fragmentado a remoção pode parar no meio com `ENOSPC`, deixando o sistema de arquivos consistente, com o que já foi movido no lugar novo. `-N` mostra o plano e, na recusa, não escreve nada.
- **A capacidade nunca diminui numa falha ou queda.** A entrada `MOVING` guarda o número da região que está chegando e o lugar e o tamanho antigos dela. Ao montar para escrita, depois de uma falha na remoção, e antes de outra remoção, a vaga volta a ser uma região vazia: no lugar antigo da outra, se a troca chegou ao disco; no próprio lugar, se não. No fim da remoção, um disco que ainda é membro tem todas as regiões; o que os rótulos já tiraram e o mapa ainda lista é aposentado na montagem. Um disco removido e não apagado que volte na montagem é ignorado.
- Quedas: cada gravação deixa um sistema de arquivos que monta e confere. Quando a região 0 muda de lugar, o mapa de regiões é gravado antes dos rótulos; uma queda entre os dois deixa rótulos apontando o lugar antigo e um mapa apontando o novo, e a montagem segue o mapa (o lugar novo foi copiado e descarregado antes). Repetir o comando termina o que faltou.
- Limites: se a vaga a recriar não aceitar gravação, a remoção seguinte e o `grow` são recusados até a montagem conseguir. Sem journal, uma queda no meio do aumento de uma região curta que assumiu uma vaga maior pode deixar o trecho novo marcado como usado até o `vibefsck`; com ou sem journal, o `vibefsck` pode precisar rodar duas vezes nesse ponto. Uma queda entre a tabela de dispositivos e os rótulos deixa o `vibefsck` acusando a tabela até a remoção ser repetida.
- Falha de gravação: se o mapa de regiões, a segunda cópia dos metadados críticos ou os rótulos não puderem ser gravados, o disco pode não dizer onde as coisas estão. Nenhuma escrita passa dali em diante (`vibefs_fs_fence`, erro de E/S), a montagem fica só leitura, e ao montar de novo vale o que está no disco.

#### Relocação de arquivos

Esvazia, com o sistema montado, as regiões que não têm vaga.

- **O que move.** Extents de dados, nós de árvore B+ (de extents, de diretório, de subvolumes e de órfãos) e chunks de inodes. Os blocos do mapa de inodes já saíam antes. O chunk 0 fica na região 0.
- **Lotes.** Cada lote é uma transação do journal, feita com as operações paradas (`vibefs_mount_data_stop` e `vibefs_mount_freeze`): copia, grava o ponteiro novo e libera o antigo na mesma transação. A liberação não é adiada porque a região em esvaziamento não entrega blocos a ninguém. Um lote move até 16 extents ou nós, 4 MiB de dados e 8 chunks, e olha até 512 arquivos.
- **Com o arquivo em uso.** Não há trava por arquivo: durante o lote nada roda, leituras inclusive. Entre os lotes, quem esperava entra, e há 20 ms antes do lote seguinte. A cópia de uma região inteira para tudo enquanto dura, inclusive as leituras, por um tempo que cresce com o que a região guarda. Medido sob carga em discos `vnd`, com regiões de 256 MiB: maior espera de 5 s. Mover tudo por arquivo foi experimentado em 24/12/2026 e descartado: a remoção levou o dobro do tempo e a maior espera foi de 14 s.
- **NetBSD.** Os pedidos ao módulo são um `sysctl`; um de escrita segura a árvore de `sysctl` da máquina, então o módulo a solta nas operações longas. Um `umount`, `mount -u` ou snapshot pedido durante uma remoção espera por ela, e enquanto espera as operações novas também.
- **Falha.** Se o commit de um lote falhar, a montagem passa a só leitura: a memória já dá o lugar antigo como livre.
- **Depois de uma queda**, o que foi movido fica movido; repetir o comando termina. Não há retomada automática, e a marca "esvaziando" não é gravada em disco. A segunda cópia dos metadados críticos muda de lugar em duas gravações (rótulos, depois a liberação do lugar antigo); uma queda entre as duas deixa esses blocos marcados sem dono, a remoção recusa com "run vibefsck", e depois do `vibefsck` (desmontado) ela termina. Nenhum dado se perde.
- **Quem usa.** Hoje só a remoção de disco. Abrir um trecho contíguo para o journal de um nó novo (fase 3) e desfragmentar ficam para depois.

#### Journals da fase 3 (desenho preliminar)

Com mais de um nó o journal é obrigatório: um nó sem journal que caísse deixaria estruturas compartilhadas pela metade, sem nada para os outros reaplicarem. Não há sistema com uns nós com journal e outros sem, e o journal não pode ser removido enquanto houver mais de um nó (`journal remove` terá de recusar). Os journals dos demais nós usam inodes próprios, então a exigência de hoje de que o log seja o inode 12 passa a valer só para o primeiro.

Um journal por nó (a tabela de logs já tem uma entrada por servidor), cada um numa região própria, de preferência em discos diferentes, para não disputarem a mesma fila. Sem um trecho contíguo livre em `node add`: primeiro uma região vazia, depois um journal menor (até 32 MiB), por último a relocação.

### Arquivo de inodes (em implementação)

Decidido em 23/12/2026: o número do inode deixa de ser um endereço. Ele passa a ser a **posição num arquivo de inodes**, e os blocos desse arquivo podem mudar de região sem mudar número nenhum. Este é o único formato: o desenho anterior, em que o número era o endereço, não é mantido nem lido (projeto experimental, sem usuários).

**Número e chunk.** Inode `i`: chunk `i/64`, bloco `(i%64)/8` dentro do chunk, slot `i%8`. Um chunk são 64 inodes em 8 blocos contíguos (32 KiB), dentro de uma região, em qualquer região. O índice 0 é "nenhum" e o 1 fica reservado (raiz no FUSE).

**Mapa: tabela plana e duplicada, não árvore.** Um nó de árvore perdido esconderia milhares de inodes, e a árvore copy-on-write não tem cópia.

- *Bloco de mapa*: cabeçalho comum, número `k`, dono (fase 3) e 126 entradas de 32 bytes {endereço do chunk (0 = nenhum), máscara de livres, época, flags}: 8 064 inodes por bloco. Cada bloco existe **duas vezes**, em discos diferentes quando há dois ou mais; na leitura vale a versão maior, e a outra é refeita.
- *Índice do mapa*: arquivo de sistema com um par de endereços por bloco de mapa, na região 0, com os extents no inode e no conjunto crítico (R31). O `newfs` pré-aloca blocos, e o índice cresce pelo mesmo caminho do `grow`.
- Cada inode grava a **época** do chunk, para uma cópia velha, com número e CRC válidos, ser recusada.

**Chunk 0** fica na região 0, com o endereço no superbloco, e guarda os inodes de sistema e a raiz. O conjunto crítico passa a ser os blocos de inodes de sistema, o mapa de regiões, a tabela de dispositivos e o índice do mapa. O journal é achado pelo inode no chunk 0, sem consultar o mapa.

**Tradução.** Na montagem, o mapa vai para a memória (cerca de 5 MB para 10 milhões de inodes); traduzir um número não faz E/S nem falha. Se as duas cópias de um bloco de mapa estiverem ruins, os inodes dele dão EIO e a montagem para escrita é recusada. A tradução fica em `core/vibefs_imap.[ch]`; ninguém guarda endereço de inode fora dela e do cache.

**Alocação.** Saem a árvore de grupos, a raiz dela no cabeçalho da região e o contador de inodes livres (vira a soma das máscaras). A localidade se mantém: arquivo novo vai para a região do chunk do pai. Um chunk todo livre tem os slots gravados como livres e os blocos devolvidos com liberação adiada (R09).

**Conferência.** O `check` ganha um passo antes dos diretórios: índice, as duas cópias, chunks sem sobreposição, número, época e máscara de cada slot. Mapa ou bloco de inodes ilegível é problema estrutural: não se libera espaço nem se refaz contagem de links. O `fsck` copia a cópia boa sobre a ruim, refaz máscaras e, só com confirmação, reconstrói um bloco de mapa varrendo os blocos de inodes (excluído o log do journal, que guarda imagens antigas).

**Relocação.** Ver "Relocação de arquivos". Não há mapa de bloco para dono: esvaziar uma região varre todos os inodes (inclusive órfãos abertos) e as árvores de subvolumes e órfãos.

**Fase 3.** A posse é por bloco de mapa (campo dono): cada nó aloca só nos seus blocos e cria chunks nas suas regiões, sem estrutura global disputada.

**Etapas**, cada uma com os testes passando:

1. Isolar a tradução de número para endereço, sem mudar o formato.
2. Módulo do mapa (`vibefs_imap`), com testes próprios, ainda sem uso.
3. Troca do formato: `newfs`, montagem, alocador, cache, R31, `check`, `fsck`, ferramentas e testes.
4. Robustez: queda injetada em cada gravação, corrupção dirigida, reconstrução no `fsck`.
5. Relocação de extents e nós de árvore.
6. Relocação de chunks e blocos de mapa; remover disco com tudo espalhado.
7. Preparação da fase 3.

### Autossuficiência e importação (R25)

- Cada disco se apresenta sozinho: `fs_uuid`, nome, `dev_uuid`, índice e a lista de todos os membros.
- Nada depende de caminho ou de ordem: os discos podem voltar como `sd` em vez de `wd`, em outra controladora, como iSCSI ou como arquivo de imagem.
- Journal, subvolumes, propriedades e configuração do cluster ficam dentro do sistema de arquivos.
- A segunda cópia dos metadados críticos da região 0 (R31) é achada pelo superbloco de qualquer disco, por disco e posição física, sem depender do mapa de regiões nem de caminhos.
- `vibefsctl scan [-pv] [-S setor] [disco...]` lê os discos e lista os sistemas de arquivos encontrados, agrupados por `fs_uuid`, sem gravar nada: os discos presentes (índice, `dev_uuid`, caminho, tamanho, estado, geração) e os que faltam (índice e `dev_uuid` vindos da lista de membros dos rótulos). Sem discos na linha de comando, no Linux ele percorre `/proc/partitions`, lê só discos inteiros cujo GPT é nosso ou que não têm GPT, e partições de discos sem GPT nosso; em outros sistemas os discos são nomeados. Além de presentes e faltando, marca: duplicatas (outro conjunto com o mesmo `fs_uuid`, o caso da cópia do storage), cópia de snapshot (marca de congelamento), marcas de congelamento diferentes entre discos (cópia incompleta), recreate que não terminou (identidade pendente), gerações diferentes, sujo e rótulo danificado. `-p` dá uma linha por fato, campos separados por tab (`fs`, `disk`, `missing`, e `other` com `-v`), para scripts; `-v` mostra também o que não é Vibe FS. Código de saída 0 se a varredura rodou, 1 em erro.
- `mount -t vibefs NOME /mnt` funciona direto: o `mount_vibefs` faz a varredura em espaço de usuário e entrega a lista de discos ao kernel. Também aceita a lista explícita, por exemplo `-o dev=/dev/wd2,/dev/wd3`.

### Disco faltando

- Sem opção, a montagem é recusada.
- Com `-o degraded`, monta só leitura, para resgate; leituras de regiões ausentes devolvem erro de E/S.
- Disco que some com o sistema montado (R30): o erro persistente deixa o sistema só leitura, sem perder o que já está no disco. O estado, o disparo, a consulta e a volta ao normal estão em "Camada de operações". Quando o disco volta, o sistema é remontado: na fase 1, depois do `vibefsdebug check`; na fase 2, com o replay do journal.
- O disco da região 0 não é indispensável para abrir: os metadados críticos dela (mapa de regiões, tabela de dispositivos e inodes de sistema) têm cópia em outro disco (R31), e com `-o degraded` o sistema de arquivos abre e é descrito, só leitura. O que mora na própria região 0 (diretório raiz, tabela de subvolumes) dá erro de E/S enquanto o disco faltar. Faltando o disco da cópia, o da região 0 basta; faltando os dois, não há como abrir.

### Proteção multihost

Enquanto montado, o rótulo registra a máquina que montou e o slot 0 da área de batimento recebe um contador atualizado a cada poucos segundos. Se o sistema de arquivos está sujo e o batimento se move, a montagem é recusada, em outra máquina ou na mesma. Na fase 3, o controle de membros do cluster assume esse papel.

- O slot 0 é o bloco 0 do arquivo da área de batimento. A cada intervalo (5 s por padrão, ajustável), o contador e a versão do bloco sobem, e entram a data, o UUID e o nome da máquina. A gravação vai direto ao disco, com flush, sem passar pelo cache nem pelo journal.
- O batimento só roda em montagem de gravação com `MULTIHOST`. A primeira batida vem logo depois dos rótulos sujos, e a última, antes de os rótulos ficarem limpos na desmontagem.
- Ao montar para gravação um sistema sujo com `MULTIHOST`: lê o contador, espera dois intervalos e relê. Se mudou, recusa com `EBUSY`, dizendo o nome da máquina que bate. As datas das duas máquinas nunca são comparadas.
- Com o contador parado, vale a regra do sistema sujo: só leitura, ou `-f` (ver "Montagem e desmontagem").
- `-f` monta sem esperar nem conferir o batimento.
- Sem `MULTIHOST`, não há batimento, e um sistema sujo é recusado na hora.
- O UUID e o nome da máquina vêm da camada de SO. Em espaço de usuário, o UUID sai do `/etc/machine-id` (ou `/var/lib/dbus/machine-id`); sem ele, de um hash do nome da máquina. No kernel NetBSD, a origem é definida junto com o módulo.
- O campo de estado do slot ainda não tem valores definidos e fica em 0.

## Journal

### Tipo

Journal físico de refazer (redo): grava a imagem nova de cada metadado alterado, e a recuperação copia essas imagens para o lugar delas. Duas unidades de registro:

- o bloco de metadados inteiro (4 KiB), para nós de árvore, mapas de bits e cabeçalhos de região;
- só o inode (512 bytes), quando a mudança é num inode.

Registrar só os bytes alterados, como o JFS, é uma otimização futura, como nova versão do formato do log.

### Regra da versão

Todo bloco de metadados e todo inode têm um contador de versão que sobe a cada alteração. Na recuperação, um registro só é aplicado se a versão dele for maior que a do disco. O replay fica idempotente e seguro mesmo repassando o log de um servidor morto enquanto outros continuam trabalhando (fase 3).

### Onde fica

- Arquivo de sistema com extents pré-alocados e contíguos, apontado pela tabela de logs. Fica dentro do sistema de arquivos (R25).
- A tabela de logs nasce com uma entrada; na fase 3, uma por slot de servidor.
- Tamanho padrão: 0,1% do sistema de arquivos, entre 32 MiB e 1 GiB, ajustável no `newfs`.
- Log num disco separado (SSD), como membro com papel "log", fica para depois.

### Ciclo de uma transação

1. **Reserva** o pior caso de espaço no log; se estiver cheio, espera o checkpoint.
2. **Altera** os blocos no cache, que ficam presos sem poder ir para o disco.
3. **Commit em grupo:** várias transações numa escrita só. Cada uma tem descritor (endereço, versão e tamanho das imagens), as imagens e um registro de commit com CRC32C cobrindo tudo. O checksum detecta commit pela metade.
4. **Checkpoint:** os blocos são gravados no lugar definitivo com calma; quando todos os de uma transação estão gravados, o início do log avança. O log é circular.

Intervalo de commit: 5 segundos por padrão, ajustável na montagem.

### Dados: só modo ordenado

Os dados de um arquivo são gravados antes do commit da transação que alocou seus blocos, com flush de cache do disco (`DIOCCACHESYNC` no NetBSD). Se o dispositivo não aceita o ioctl (`ENOTTY`, `EOPNOTSUPP`, `ENODEV`), o módulo segue e avisa no log, uma vez por disco, na primeira descarga (a da montagem para escrita). Depois de uma queda, nunca aparece lixo de outro arquivo dentro de um arquivo. Não há modo writeback nem journal de dados; os dados inline do inode entram no log naturalmente. A escrita pelo cache de páginas, ainda não implementada, está desenhada em "Caminho de escrita com cache".

### Operações longas

Truncar um arquivo enorme, apagar um subvolume ou esvaziar uma região viram sequências de transações pequenas, com o progresso gravado na lista de órfãos ou no mapa de regiões.

### Recuperação na montagem

1. Com `RECOVER` ligada, lê o log do último checkpoint até o último commit válido.
2. Aplica os registros pela regra da versão.
3. Processa a lista de órfãos.
4. Retoma as operações longas interrompidas.

### Como está implementado (fase 2)

O que o código faz hoje, e onde se afasta do desenho acima (o desenho geral segue valendo; o que muda é que a primeira implementação é mais simples e igualmente segura):

- **Uma transação é um `sync`.** O `sync` (do usuário, da thread de gravação a cada 5 s, do `fsync`, da desmontagem) segura as operações que mudam metadados, copia todos os blocos de metadados sujos (as *imagens*, já seladas), solta as operações, grava as imagens no log, confirma (commit), grava as imagens nos lugares delas e avisa o log. Nenhum bloco de metadados vai ao lugar definitivo senão por uma transação; o cache cresce em vez de gravar um bloco sujo para abrir espaço (até 4 vezes o tamanho; as operações pedem um commit quando o sujo passa da metade).
- **Operação atômica.** As operações do VFS (`vibefs_vfs_*`) ficam entre `vibefs_mount_txn_enter` e `vibefs_mount_txn_leave` (no portão da camada de operações). O commit espera todas saírem e segura as novas só pelo tempo de copiar as imagens. Assim uma transação nunca tem metade de uma operação. O `sync` em si não conta como operação (senão esperaria por si mesmo).
- **Só uma transação no log.** A seguinte só começa depois que o superbloco do journal diz que a anterior está no lugar. O log não precisa de início e fim circulares, a regra da versão não é necessária (as imagens são blocos inteiros e repetir um replay é inofensivo) e a recuperação lê no máximo uma transação. O `RECOVER` não é usado: uma queda deixa os rótulos sujos, e um sistema com `LOG` sujo é montado sem `-f`, com replay.
- **Ordem.** Antes de gravar o log, flush dos discos (os dados dos arquivos, gravados direto, já estão no disco: modo ordenado). Commit: descritores, imagens e bloco de commit, depois flush. Checkpoint: imagens nos lugares (os blocos críticos da região 0 seguem a ordem do R31), flush, superbloco do journal, flush. Os blocos liberados só voltam ao alocador depois disso (R09). Os blocos da transação ficam fixos no cache (não são despejados) até o checkpoint terminar.
- **Falta de espaço.** Uma operação não pode dar `sync`. Por isso o alocador, com o disco quase cheio e blocos pendentes, pede um commit antes de a próxima operação começar (`vibefs_alloc_wants_commit`).
- **Log menor que o sujo.** Se há mais blocos sujos que o log comporta, o commit é partido em vários (um aviso no log do sistema); só nesse caso uma operação pode ficar dividida entre duas transações. Com o tamanho padrão (32 MiB, 8.000 blocos) não acontece.
- **Montagem só leitura** não faz replay (não grava): se há transação confirmada e fora do lugar, recusa com `EBUSY` e a mensagem diz para montar uma vez para escrita ou rodar `vibefsdebug journal -r`. `vibefsdebug check` aponta a transação pendente.
- **Sem journal.** Um sistema feito sem journal (`newfs_vibefs -j 0`, ou da fase 1) funciona como antes: o bit `LOG` não está ligado e nada disto vale.
- **Depois da formatação:** `vibefsctl journal add [-s tamanho] disco...` e `vibefsctl journal remove disco...`, com o sistema desmontado em todas as máquinas. O inode 12 é reservado pelo `newfs` mesmo sem journal. `add` precisa de um trecho livre contíguo na região 0; sem ele, recusa (abrir espaço depende da relocação).
- **`newfs_vibefs -j tamanho`** (padrão 0,1%, de 32 MiB a 1 GiB e no máximo metade da região 0, ou seja, 512 MiB com regiões de 1 GiB; `0`, sem journal; um tamanho pedido que não cabe na região 0 é recusado). O log é um inode de sistema (slot 9 do primeiro grupo da região 0) com uma só extensão em região 0, logo depois da área de batimento; a entrada 0 da tabela de logs aponta para ele.

## Integração com sistemas operacionais

### Arquitetura do código

- **Núcleo vibefs** em C portátil, licença BSD: formato, árvores B+, alocador, journal, cache de metadados, diretórios e inodes.
- **Camada fina de SO** abaixo do núcleo: E/S de bloco, travas, memória, tempo e threads.
- **Clientes do núcleo:**
  - módulo do kernel NetBSD (`vibefs.kmod`);
  - `rump_vibefs`: o mesmo módulo em espaço de usuário via p2k/puffs, como o `rump_ffs`;
  - driver FUSE no Linux (libfuse low-level);
  - ferramentas de usuário e testes.

Portar para outro sistema operacional significa escrever só a camada de SO e a cola com o VFS dele.

### Convenções do código

- C11, compilando sem avisos com `-Wall -Wextra -Werror` em gcc e clang, e com o mesmo Makefile no GNU make e no BSD make.
- Identificadores e comentários do código em inglês; especificação, documentação e mensagens de commit em português.
- Todo arquivo-fonte começa com o cabeçalho completo da licença BSD de 2 cláusulas (linha SPDX, copyright de Vicente Melo e o texto das duas cláusulas), como na árvore do NetBSD.
- Campos little-endian das estruturas do disco usam tipos de bytes (`vibefs_le32_t` é um `struct` com `uint8_t b[4]`), lidos e gravados só por funções de acesso. Usar um campo como inteiro é erro de compilação, e as estruturas não têm alinhamento nem preenchimento implícito. `_Static_assert` confere o tamanho e o offset de cada campo.

### Divisão de responsabilidades

| Parte | Quem cuida |
| --- | --- |
| Cache de metadados e journal | O núcleo, com cache próprio, igual em todos os sistemas |
| Cache de dados | O sistema operacional: page cache do kernel no FUSE; no NetBSD, `write` e `mmap` pelo UBC com gravação por trás (ver "Caminho de escrita com cache") |
| Vnodes | `vcache` do NetBSD, com o número do inode (64 bits) como chave |
| Travas | Por inode, por região e do journal, dentro do núcleo; desenhadas para virar tokens na fase 3 |

O WAPBL do NetBSD (`vfs_wapbl.c`) serve de estudo sobre integração com o buffer cache, mas não é reaproveitado: não tem a regra de versão por bloco nem o modo ordenado de dados.

### Cache de metadados

- Tamanho fixo, 64 MiB por padrão, ajustável na montagem.
- Interface só por cópia: ler e gravar um bloco inteiro, ler e gravar um inode. Quem chama nunca segura referência a um buffer do cache.
- O checksum é conferido uma vez, na leitura do disco, e calculado na gravação. O bloco em memória não é conferido de novo a cada acesso: supõe-se que a memória não corrompe (decisão por desempenho).
- Na leitura do disco, o cache confere o checksum. Um bloco com cabeçalho danificado é recusado. Num bloco de inodes, cada slot é conferido sozinho: só o slot danificado é recusado, até ser regravado inteiro.
- Gravar só marca o bloco como sujo; num bloco de inodes, marca o slot. Versão e checksum são calculados na ida ao disco: o bloco com cabeçalho é selado inteiro, com a versão aumentada; no bloco de inodes, só os slots sujos ganham versão nova e checksum, e os outros seguem como estão no disco.
- A versão no cache nunca volta: quem grava uma cópia lida antes de outra gravação não baixa a versão que o cache já tem.
- Substituição 2Q (Johnson e Shasha, VLDB 1994), para uma busca ou um backup que passa por tudo uma vez não esvaziar o cache. Um bloco novo entra numa fila de experiência (primeiro a entrar, primeiro a sair), com um quarto do tamanho do cache. Ao sair dela, só o endereço é lembrado (os fantasmas, metade do número de blocos do cache). Pedido de novo enquanto é lembrado, o bloco vai para a fila principal, onde sai o usado há mais tempo. Usar um bloco em experiência não o promove: os 8 inodes de um bloco, lidos em seguida, valem um uso.
- Despejo: sai o bloco limpo mais antigo da fila de experiência, se ela passou da sua parte; senão, o da fila principal; se a fila escolhida não tem bloco limpo, o da outra. Se só há sujos, o mais antigo é gravado e então sai.
- Um bloco liberado é esquecido por inteiro, inclusive o endereço: reusado, ele começa em experiência.
- Os fantasmas são alocados na montagem, de 8 a 10 bytes por bloco de cache (128 KiB no padrão de 64 MiB).
- Uma thread grava os blocos sujos a cada 5 segundos (ajustável). Também gravam o `sync`, a desmontagem e a falta de espaço no cache.
- Cada lote vai em ordem de endereço e termina com flush de todos os discos.
- Uma escrita que falha deixa o bloco sujo, para nova tentativa.
- A árvore B+ usa o cache pela interface de blocos da árvore; ao liberar um bloco, ele sai do cache antes de voltar ao alocador.
- Na fase 1, sem journal, uma queda pode deixar os metadados incoerentes. O rótulo sujo avisa disso, e `vibefsdebug check` confere o sistema.

#### Tamanho dinâmico do cache

Os 64 MiB fixos são pouco para um sistema com milhões de arquivos em uso (cada inode ocupa 512 bytes no disco: 10 milhões de inodes são 5 GiB). O tamanho passa a seguir o uso, entre um piso e um teto.

- **Por montagem.** Cada ponto de montagem tem o seu piso e o seu teto. Não há teto geral: os tetos se somam, e a conta da memória de várias montagens é do operador.
- **Cresce com o uso.** O cache começa vazio e cresce conforme os blocos são lidos, até o teto. O tamanho do sistema de arquivos não entra na conta: arquivos que ninguém usa não ocupam memória.
- **Opções de montagem.** `cachemin=` e `cachemax=`. Um número puro é em MiB; com `%`, é porcentagem da RAM total, convertida na montagem. Padrões: `cachemin=64` e `cachemax=10%` (pontos de partida, a confirmar medindo). `cachemin` maior que `cachemax` recusa a montagem com uma mensagem. O `cache=N` de hoje continua valendo, como tamanho fixo (piso e teto iguais a N).
- **Máquina pequena.** O piso padrão também precisa de um limite proporcional à RAM.
- **Encolhe sob pressão.** Quando falta memória (NetBSD: livre abaixo de `uvmexp.freetarg`; Linux, no FUSE: menos de 5% disponível), o cache para de crescer acima do piso, e a thread de gravação libera a cada volta um oitavo do que está acima do piso, só blocos limpos; os alterados saem depois de gravados. Uma montagem só leitura não tem essa thread: nela o cache para de crescer, mas parado não encolhe. O piso não é alocado na montagem: só diz até onde a pressão pode fazer o cache descer. O cache de metadados cede depois do cache de dados.
- **Excesso com journal.** Com tudo alterado, o cache passa do teto até a transação sair: no máximo 3 vezes o teto a mais, limitado a 128 MiB.
- **Envelhecimento (opcional, não implementado).** Liberar blocos sem uso há horas, sem passar do piso, pela thread que já grava os sujos. Serve sobretudo ao FUSE e a quem quer o consumo baixo depois de um pico.
- **Ver e mudar.** `vibefsctl cache ponto` mostra, por montagem, o uso, o piso, o teto, os acertos e os despejos; `-m N` ou `-m N%` muda o teto sem desmontar.
- **Memória fixa ou não.** No NetBSD o cache é memória do kernel e nunca vai para o swap. No FUSE é memória do processo e pode ir; travá-la (`mlock`) é uma decisão em aberto.
- **Substituição.** 2Q, descrito acima. Com o cache de tamanho variável, o tamanho das duas filas e dos fantasmas acompanha o teto. O SIEVE foi estudado e descartado: toques seguidos no mesmo bloco o fazem perder o conjunto quente numa varredura.
- **Relacionado.** O CRC32C é calculado em software, byte a byte; a instrução do processador (SSE4.2, ARMv8) reduz o custo de cada leitura e gravação de metadados sem mudar o formato.

### Possível melhoria: repensar as travas

Anotação para desempenho, sem compromisso e fora dos requisitos. Hoje duas travas únicas por montagem cobrem operações inteiras: a de nomes (`ix_nslock`, exclusiva para toda mudança de diretório, em qualquer diretório) e a do cache de metadados (`c_lock`). O FFS trava por diretório. No build do Enlightenment o `sys` do Vibe FS é cerca de 1,55 vez o do FFS; quanto disso é disputa de trava não foi medido.

Antes de mudar, medir com `lockstat` durante o build. Candidatas: trava por diretório (com uma ordem definida para o `rename` entre diretórios), trava do cache dividida por faixas de endereço, leitura sem trava nos caminhos de consulta (RCU ou `pserialize` no NetBSD, contadores de sequência) e faixas do alocador por CPU. A proteção contra ciclos de diretório e a ordem das travas têm de continuar valendo.

### Montagem e desmontagem

Na montagem:

1. Lê os rótulos de todos os discos; vale o de maior geração. Disco faltando: ver "Disco faltando".
2. Versão do formato desconhecida: recusa. Bit `incompat` não suportado: recusa. Bit `ro_compat` não suportado: só leitura.
3. A montagem só leitura não grava nada: nem rótulos, nem batimento, nem metadados.
4. Sistema sujo, montagem de gravação: com `MULTIHOST`, primeiro a conferência do batimento (ver "Proteção multihost"); depois, recusa com mensagem que sugere montar só leitura ou rodar `vibefsdebug check`. `-f` força.
5. Grava os rótulos como sujos, com geração +1, data e contagem de montagens e a máquina que montou. Só então começam o batimento e o cache. Na montagem de gravação, entre o batimento e o cache, regrava a cópia que perdeu de cada metadado crítico da região 0 (R31, "Cópia dupla dos metadados críticos da região 0").
6. Se algo falha depois do passo 5, os rótulos voltam ao estado anterior, porque nenhum metadado foi gravado: limpo, ou sujo se a montagem foi forçada depois de uma queda.

Na desmontagem: para a thread de gravação, grava o resumo de espaço livre e todos os blocos sujos (ordem de endereço, flush), libera os blocos pendentes do alocador e grava de novo (repetindo enquanto algum `sync` ainda soltar blocos), grava os rótulos limpos (geração +1, com o próximo valor do contador de gerações de inodes) e só então para o batimento. Se alguma escrita falha, ou se o alocador perdeu blocos ou deixou uma região pela metade durante a montagem, os rótulos ficam sujos e a desmontagem devolve o erro.

Ordem de escrita:

- Rótulos sujos, com flush, antes de qualquer metadado.
- Blocos sujos em ordem de endereço, com flush ao fim de cada lote. Os blocos críticos da região 0 (R31) têm a sua própria ordem, dentro do lote: original, flush, segunda cópia, flush.
- Rótulos limpos só depois de todos os blocos sujos e do flush.
- Rótulos: primários de todos os discos, flush, reservas, flush. Cada disco mantém a sua parte própria do rótulo; a parte compartilhada é igual em todos.

### Kernel ou espaço de usuário

**Fases 1 e 2 (nó único)**

| Plataforma | Onde roda |
| --- | --- |
| NetBSD, módulo do kernel | Tudo no kernel, sem daemon permanente |
| NetBSD, `rump_vibefs` | Um processo em espaço de usuário; opcional, para desenvolvimento ou para quem não quer módulo no kernel |
| Linux, FUSE | O próprio daemon FUSE, com o sistema de arquivos inteiro dentro dele |

- O trabalho em segundo plano roda em threads do kernel: commit e checkpoint do journal, órfãos, esvaziamento de regiões, remoção de subvolumes, batimento multihost.
- As ferramentas de usuário rodam só quando chamadas: `mount_vibefs` faz a varredura e entrega a lista de discos ao kernel; `vibefsctl` pede operações ao kernel por ioctl no ponto de montagem, e o kernel executa.

**Fase 3 (cluster)**

| Parte | Onde | Por quê |
| --- | --- | --- |
| RPC de metadados ao mestre, empréstimos de extents, invalidação de cache | Kernel, com sockets do kernel | Está no caminho de toda operação; um desvio pelo espaço de usuário custaria uma ida e volta a cada `open` ou `create` |
| Batimento e autocercamento | Kernel | Precisa funcionar mesmo com o daemon travado ou morto |
| Membros, quórum, eleição do mestre, comandos SCSI-3 PR, `cluster enable`, `node add` | Daemon `vibefsd` em espaço de usuário | Lógica complexa, fora do caminho de cada operação; mais fácil de escrever, depurar e reiniciar |

- Se o `vibefsd` morre, o kernel para de renovar o batimento, e o nó sai do cluster de forma segura; os outros o cercam e seguem.
- É um meio-termo entre o GPFS (quase tudo no daemon `mmfsd`) e o OCFS2 (quase tudo no kernel).
- As chamadas de rede também passam pela camada de SO do núcleo, então o mesmo código de cluster roda no kernel do NetBSD e no daemon FUSE do Linux, onde o `vibefsd` pode ser o mesmo processo.

### mmap, DIO e CIO (R27)

**mmap**

- NetBSD: vem do UBC/genfs (o `rump_vibefs`, pelo p2k, não tem `mmap` próprio). Em `MAP_SHARED` com escrita, o bloco é alocado na falha de página; buracos e extents "não escritos" já são tratados pelo formato.
- FUSE: pelo page cache do kernel Linux.
- Cluster: revogar um empréstimo também invalida páginas mapeadas. Funciona, mas dois nós gravando via mmap no mesmo trecho ficam disputando e ficam lentos.

**DIO (`O_DIRECT`)**

- NetBSD: o módulo não usa `genfs_directio`, que depende de `VOP_BMAP` e `VOP_STRATEGY` (o Vibe FS faz a E/S pela camada de dispositivo do núcleo). O pedido passa por um buffer do kernel direto para o núcleo, sem ficar em páginas; há uma cópia. Antes de escrever, as páginas em cache do trecho são gravadas e descartadas (em unidades de bloco de dados inteiro), e nenhuma falha de página cria outra no meio (`genfs_node_wrlock`); na escrita concorrente, que não toma essa trava, cada pedaço gravado tem as páginas lidas no meio do caminho descartadas.
- Pedidos desalinhados seguem o mesmo caminho; o núcleo lê e regrava os blocos parciais. Na leitura, um trecho que tenha páginas em memória é lido delas, sem gravar nada antes: elas têm o dado mais novo, e forçar a gravação prenderia a leitura durante um freeze.
- Espaço novo: como na escrita sem cache, o dado vai para o disco antes da transação que o torna visível (modo ordenado).
- FUSE: opção `direct_io` do libfuse por abertura com `O_DIRECT`; o daemon grava no disco antes de responder.
- Cluster: melhor caso, sem coerência de cache a manter.

**CIO (Concurrent I/O)**

DIO sem a trava exclusiva: várias threads gravam em trechos diferentes do mesmo arquivo ao mesmo tempo, coordenadas pela aplicação (tipicamente um banco de dados). A ordem de duas escritas que se sobrepõem não é definida.

- Cada inode tem duas travas: a de E/S, que pode ser compartilhada, e a da árvore de extents e do tamanho.
- A escrita concorrente (`vibefs_ic_write_shared`) vale só para **sobrescrita alinhada em 4 KiB de blocos já escritos, dentro do tamanho em disco, sem nada pendente**: pega a trava de E/S compartilhada e a da árvore só nos passos curtos. Ela não aloca, não estende e não converte extents; qualquer outro caso volta (`EAGAIN`) pelo caminho normal, com a trava de E/S exclusiva. Arquivos só de acréscimo, imutáveis ou com setuid/setgid também vão pelo caminho normal.
- Com o arquivo pré-alocado **e já preenchido** (bancos de dados fazem isso), todas as escritas são concorrentes. Um `posix_fallocate` sozinho não basta: a primeira escrita de cada bloco converte o extent e é serializada.
- NetBSD: o `vn_write` chama o `write` com a trava do vnode exclusiva. Para um arquivo CIO, a escrita alinhada dentro do arquivo solta essa trava enquanto o dado vai para o disco, protegida por `fstrans` contra desmontagem forçada e `revoke`, e a retoma no fim. A trava também guarda a posição do descritor, por isso ela só é solta em escrita **posicional** (`pwrite`/`pwritev`, o que os bancos de dados usam): o módulo a reconhece porque nenhum descritor de escrita do processo para o arquivo está na posição do pedido. Um `write` comum, e um `pwrite` que coincida com essa posição, ficam com a trava e são serializados. Só com `O_DIRECT`, sem CIO, a trava fica: é DIO, serializado como no FFS.
- Linux (FUSE): o daemon grava em paralelo, mas quem libera escritas paralelas no mesmo arquivo é o kernel, com `FOPEN_PARALLEL_DIRECT_WRITES` (libfuse 3.15 ou mais novo). Nas versões anteriores (a 3.10 do Oracle Linux 9, por exemplo) o kernel continua serializando por inode, e o flag não tira o arquivo do cache: isso não traria ganho e impediria `mmap` compartilhado. Com libfuse 3.15 ou mais novo, um arquivo CIO é aberto com `direct_io` e **não aceita `MAP_SHARED`** (salvo kernels que permitam `mmap` com `direct_io`).
- Ativação: `-o cio` no `mount_vibefs` do NetBSD (o sistema de arquivos inteiro) ou o flag `CIO` no inode, com `vibefsctl cio on|off|status caminho...` em arquivos ou diretórios; arquivos novos herdam o flag do diretório. Só o dono ou o superusuário muda o flag. A ferramenta usa um `ioctl` (`vibefs_ioc.h`), igual no módulo e no FUSE. No FUSE o flag vale a partir da próxima abertura, e não há `-o cio`.
- Formato: só um bit nas flags internas do inode.

### Caminho de escrita com cache

No NetBSD (módulo e rump) o dado passa pelo cache de páginas e desce depois. Decisão (22/12/2026): aceita-se que, numa queda, o dado recente sem `fsync` se perca, como no FFS e no ext4. No FUSE nada muda: o `writeback_cache` segue desligado e o `vibefs_ic_write` continua como está.

**O que continua garantido**

- Nunca aparece dado de outro arquivo dentro de um arquivo.
- O sistema de arquivos continua consistente, com o mesmo journal.
- O que o `fsync`, `O_SYNC` ou `O_DSYNC` confirmou está em mídia estável.

**O que deixa de valer:** um arquivo gravado há pouco e sem `fsync` pode voltar de uma queda mais curto, com zeros em trechos recentes, ou, numa sobrescrita, com uma mistura de dado velho e novo. A janela é o intervalo do `syncer` do NetBSD (dezenas de segundos), não os 5 s do escritor de metadados.

**Três passos no núcleo**

1. **Mapear** (`write` e falha de página de escrita): sob as travas do inode, aloca os buracos como extents "não escritos", **reserva os blocos de metadados do pior caso** das conversões pendentes (um extent dividido em três pode pedir nós novos na árvore) e muda o tamanho **em memória**. O `ENOSPC` aparece aqui, para quem chamou.
2. **Gravar** (depois): consulta o mapa e manda os pedidos ao disco, assíncronos. Não aloca blocos.
3. **Concluir** (depois de o disco responder): marca o trecho como "escrito", se não era, avança o tamanho **em disco** e devolve a reserva.

O inode passa a ter dois tamanhos: o de memória, que `stat` e `read` usam, e o de disco, que vai nas transações. **Toda** E/S de dado que termina além do tamanho em disco passa pelo "concluir", mesmo num extent já escrito (um acréscimo no último bloco, por exemplo); só a sobrescrita inteiramente abaixo dele o dispensa. O tamanho em disco é o maior entre o que já valia e o fim do trecho concluído, limitado ao de memória. Operações sem dado pendente (truncar que aumenta, `fallocate`, arquivo inline) mudam os dois tamanhos na própria transação.

**A E/S só termina quando o "concluir" termina.** Até lá as páginas continuam ocupadas (o `biodone` delas só é entregue depois da conversão) e não podem ser liberadas nem relidas. Sem isso, uma releitura acharia o extent "não escrito", devolveria zeros e uma escrita parcial poderia gravá-los por cima do dado. Toda espera por E/S neste desenho inclui o "concluir".

**Regras de ordem**

- **R1. Commit não espera dado.** Um extent só vira "escrito" depois que a E/S terminou, e o flush dos discos antes do log (já existente) leva esse dado à mídia antes de o mapa ser confirmado.
- **R2. Blocos só são liberados sem E/S em voo.** Truncar, apagar, furar buraco e o desfazer de um "mapear" primeiro descartam as páginas do trecho e esperam a E/S já enviada, com o "concluir"; só então tiram os blocos do mapa. A liberação adiada até o commit não basta: uma escrita atrasada poderia cair num bloco já reutilizado, e um "concluir" atrasado marcaria como escrito um extent novo.
- **R3. Cópia de região é uma barreira para o dado.** Remover disco, diminuir e congelar seguem esta ordem: (1) fechar o envio de gravações de dado (o `syncer` pula a montagem, o `pagedaemon` recebe `ENOMEM` sem esperar, o `write` que espera fica parado); (2) esperar toda a E/S e os "concluir"; (3) só então congelar as operações de metadados (`vibefs_mount_freeze`) e sincronizar; (4) copiar e trocar o mapa; (5) reabrir. Páginas ainda sujas são gravadas depois, já pelo mapa novo, porque o endereço é consultado no envio. O núcleo não conhece as páginas: a montagem tem três ganchos do sistema operacional, "gravar o que está sujo", "parar o dado" e "retomar". O congelamento grava o sujo antes de parar.
- **R4. A unidade de conversão é o bloco de dados.** Com bloco de dados maior que a página, a primeira gravação de um bloco "não escrito" grava o bloco inteiro (o que não está no cache vai como zeros). Duas gravações no mesmo bloco não convertido são serializadas **até a conversão**, para os zeros de uma não apagarem o dado da outra.
- **R5. Os zeros depois do fim do arquivo** continuam sendo mantidos: a página parcial é gravada completada com zeros.

**Travas e esperas** (para não haver impasse entre E/S, commit e congelamento)

- Ninguém espera E/S, "concluir" ou o teto de sujo **dentro do portão** de transação nem com a trava de E/S do inode (`ic_io`). Truncar e `fsync` esperam antes de entrar; o `write` que bate no teto sai do portão, espera e reentra.
- O "concluir" é uma operação de metadados comum, numa thread própria: toma só `ic_lock`, nunca `ic_io` nem a trava do vnode. Como quem está no portão não espera por ele, o commit sempre consegue fechar o portão e reabri-lo.
- Durante o congelamento (R3) não há "concluir" pendente, pela própria ordem dos passos.

**`fsync` e `fdatasync`**

1. Grava as páginas sujas do arquivo e espera **toda** a E/S dele, com o "concluir", inclusive a que o `syncer` enviou.
2. Confere o erro guardado (abaixo).
3. Faz o `sync` (commit, com os flushes).

Na primeira versão o `sync` é o do sistema de arquivos inteiro, como hoje. Um `fsync` só do arquivo, que pesa para bancos de dados, fica para a otimização. `mount -o sync`, `O_SYNC` e `O_DSYNC` seguem o mesmo caminho antes de o `write` voltar.

**Erros**

Uma gravação de dado que falha por erro de disco, ou um "concluir" que falha por qualquer motivo que não se resolva repetindo (`ENOMEM` é repetido), dispara a falha de disco (R30) e o sistema passa a só leitura. O erro fica **guardado na montagem**, marcado antes de as páginas serem liberadas, e não depende de ainda haver páginas pendentes: a partir dele `fsync`, `fdatasync`, `sync`, `O_SYNC`, `close` devolvem `EIO`. A desmontagem funciona, porque recusá-la não traria o dado de volta. Se o dado se perde por disco cheio (só possível em casos de borda, já que o "mapear" reserva antes), o erro guardado é `ENOSPC` e o sistema continua gravável. A conferência vem antes, e independe, do teste de "só leitura" (no NetBSD, uma página cuja gravação falhou fica limpa, e o `fsync` seguinte não acharia nada a fazer). Nenhum erro de gravação em segundo plano pode virar um `fsync` com sucesso. Isto vale para o **dado**, que se perde. Os metadados ficam no cache e são tentados de novo, como hoje: se o disco voltar, o `sync` seguinte os grava. Hoje o `fsync`, no NetBSD e no FUSE, devolve o resultado dessa tentativa. O `sync` da montagem no NetBSD ainda devolve 0 depois de uma falha, de propósito: um erro ali faria o `umount` comum falhar.

**Memória**

- **O `pagedaemon` não grava.** Gravar exige consultar o mapa, o que toma travas do núcleo e pode ler metadados. A `gop_write` chamada por ele devolve `ENOMEM` e as páginas continuam sujas.
- **Limite de sujo.** Ao atravessar cada fronteira de 1 MiB numa escrita sequencial, a gravação do trecho anterior é disparada, como no FFS. O módulo conta as páginas sujadas pelo `write` e pela falha de escrita do `mmap`; ao passar de 1/16 da memória (no máximo 256 MiB), quem está sujando grava tudo da montagem antes de continuar. Durante uma gravação de tudo, o disparo de 1 MiB é suspenso, para ela ter fim.

**Disco cheio e a reserva**

- A reserva é do pior caso e volta quase toda quando o dado desce. Por isso, antes de devolver `ENOSPC` (em `write`, `create`, `mkdir`, `mknod`, `symlink`, `link`, mudança de tamanho e `fallocate`), o módulo grava o que está pendente em todos os arquivos e tenta mais uma vez.
- Só o que passa a ficar pendente é reservado: gravar por trás um bloco já reservado não pede reserva nova.

**Como está o módulo do NetBSD**

- `write`: "mapear" (tamanho e blocos), cópia por um buffer do kernel para as páginas (`ubc_uiomove`), disparo por MiB. `O_SYNC`, `O_DSYNC` e `-o sync` gravam o trecho e fazem o `sync`. O que não cabe no "mapear" no fim do disco vai pelo caminho direto antigo.
- `gop_write`: consulta o mapa e envia sem esperar; uma thread do módulo faz o "concluir" e libera as páginas.
- `mmap`: página lida entra somente leitura; o primeiro armazenamento falha, faz o "mapear" ali e libera a escrita. Sem espaço, o processo recebe um sinal e nada se perde.
- Truncar e furar buraco gravam e descartam as páginas do trecho antes de tirar os blocos.
- Congelar: a parada tem duas fases. Primeiro não começa mais nenhuma "seção de modificação" (truncar, furar, falha de escrita, gravação que espera) e a gravação preguiçosa é recusada; depois que as seções em andamento acabam, nada mais é enviado e se espera o que está em voo.
- Os tempos são os da escrita: a gravação por trás não muda `mtime` nem `ctime`, senão um arquivo gravado antes poderia ficar mais novo que um gravado depois (o `make` recompilaria). A exceção é o arquivo mapeado para escrita (`VI_WRMAP`), como no FFS: um armazenamento numa página já liberada não gera falha, e só a gravação o revela.
- O `mtime` posto à mão depois de um `write` (`cp -p`, `tar`) não é desfeito pela gravação por trás.
- rump: o `write` e a gravação por trás são os mesmos; `mmap` não passa pelo p2k. O rump não limpa a marca de "página em gravação" nem resuja a página recusada, e o módulo faz isso.

**Limitações conhecidas**

- Um `msync` síncrono iniciado durante um congelamento segura as páginas dele ocupadas até o descongelamento; ler essas páginas espera.
- Armazenar por `mmap` numa página já liberada para escrita, depois de um `utimes`, não atualiza o `mtime`.

**Como está o núcleo**

- As operações são `vibefs_vfs_map`, `vibefs_ic_bmap`, `vibefs_vfs_conclude` e `vibefs_vfs_unmap` (`vibefs_inode.h`, `vibefs_vfs.h`).
- "Concluir" vale por pedido de E/S, não por "mapear": cada inode guarda os trechos pendentes, que são os blocos não escritos ou que passam do tamanho em disco. Concluir um trecho que não está pendente não faz nada. Quando o conjunto esvazia, os dois tamanhos voltam a ser um.
- A reserva de metadados é um contador da montagem, com folga sobre o pior caso; o `statfs` a conta como espaço reservado. Ela é prometida antes de qualquer mudança. O dado não toma o que está prometido; os metadados podem, por cima da reserva de remoção.
- `unmap` desfaz um "mapear" que não vai ser gravado, e recebe o tamanho que o arquivo tinha antes.
- Truncar e furar buraco descartam os trechos pendentes que levam. Um bloco cortado ao meio precisa ter sido concluído antes (`EBUSY`). O `write` antigo sobre um bloco pendente também dá `EBUSY`.
- Sem os ganchos do sistema operacional, remover disco e remontar só para leitura com dado pendente respondem `EBUSY`; com eles, o dado é gravado e parado antes.

**Pontos em aberto**

- Depois de uma queda, podem sobrar extents "não escritos" além do tamanho em disco: não vazam dado, mas ocupam espaço até o arquivo ser truncado ou apagado. Registrar o inode na lista de órfãos como "truncar" resolveria.
- O custo de dividir e juntar extents no "concluir" não foi medido.

### Camada de operações (`core/vibefs_vfs.[ch]`)

É a interface que os clientes do núcleo (módulo do NetBSD, `rump_vibefs`, driver FUSE) chamam; não depende do sistema operacional. Cada operação do VFS tem uma função aqui, com os erros que o POSIX manda e na ordem em que as verificações são feitas. As camadas de baixo (`vibefs_dir`, `vibefs_inode`) não sabem de credenciais.

**Divisão entre o núcleo e a camada de SO.**

- O núcleo faz todas as verificações de permissão POSIX, para que o NetBSD e o FUSE se comportem igual. A camada de SO só monta a credencial de quem chama (`struct vibefs_cred`: uid, gid, grupos suplementares e `vc_super`) e passa. Quem decide `vc_super` é o SO (`root` no NetBSD, uid 0 no FUSE; sem `allow_other` o FUSE já limita quem chega).
- Os "hooks" do SO ficam no que o núcleo não sabe: andar o caminho um nome por vez com `vibefs_vfs_lookup`, aplicar o `umask` ao modo antes de criar, o cache de dados e de nomes, `O_TRUNC`/`O_CREAT`, e abrir FIFO, socket e dispositivo (a camada recusa abri-los com `ENXIO`).
- O superusuário passa por leitura, escrita e execução, e pelo teste de dono. Em arquivo que não é diretório, execução ainda exige algum bit `x`. Ele nunca passa pelas flags imutável e só-acréscimo, pelo estado só leitura nem pelos limites do formato.
- O SO não segura chamada em andamento quando desmonta: ele espera as operações terminarem antes de chamar `vibefs_vfs_unmount` (o NetBSD faz isso com `vflush`; o FUSE, ao sair do laço de requisições). A camada confere só o que pode conferir: arquivos abertos e referências de inode (`EBUSY`, a não ser com `force`).

**Nós e arquivos abertos.** Um nó é um `vibefs_ic` com uma referência (`vibefs_vfs_root`, `lookup`, `vget` e as operações de criar devolvem uma; `vibefs_vfs_put` solta). Um arquivo aberto (`struct vibefs_vfile`) segura o nó e as flags de abertura (`VIBEFS_OPEN_READ`, `WRITE`, `APPEND`). Arquivo apagado com o nome ainda aberto continua legível e gravável; o inode some quando a última referência é solta (`vibefs_vfs_close` ou `put`). `vibefs_vfs_open` recusa diretório para escrita (`EISDIR`), link (`ELOOP`) e os outros tipos (`ENXIO`); arquivo só-acréscimo exige `VIBEFS_OPEN_APPEND`. `vibefs_vfs_unmount(v, 0)` devolve `EBUSY` se há arquivos abertos ou inodes com referência. O `put` ou `close` que solta a última referência ainda usa a montagem para registrar uma falha de E/S; um contador de liberações em andamento (sob `vv_lock`) faz o desmontar sem força devolver `EBUSY` até elas terminarem.

**Ordem das verificações.** Nas operações de nome: montagem só leitura ou com disco falho (`EROFS`) → tipo do diretório (`ENOTDIR`) → escrita e busca no diretório (`EACCES`) → flags do diretório e do arquivo (`EPERM`) → bit sticky (`EPERM`) → o que a camada de diretórios diz (`EINVAL`, `ENAMETOOLONG`, `EEXIST`, `ENOENT`, `EISDIR`, `ENOTDIR`, `ENOTEMPTY`, `EMLINK`, `EXDEV`). Para que o teste do sticky e das flags valha para o arquivo que de fato é removido ou substituído, `unlink`, `rmdir` e `rename` o fazem dentro da camada de diretórios, sob `ix_nslock`, por uma função de guarda (`vibefs_dir_unlink_g`, `vibefs_dir_rmdir_g`, `vibefs_dir_rename_g`): a guarda roda depois de achar o nome e o tipo e antes do resto, e as versões sem `_g` passam guarda nula. Sem isso, outra thread poderia trocar o arquivo entre o teste e a remoção.

- `rename`: escrita e busca nos dois diretórios; `EPERM` se o diretório de origem, o arquivo movido ou o destino é imutável ou só-acréscimo, ou se o diretório de destino é imutável (só-acréscimo no destino aceita novos nomes, mas não substituição); sticky na origem e no destino substituído; diretório que muda de pai precisa de escrita nele mesmo (o `..` é reescrito). Depois vêm `EINVAL` (para dentro de si mesmo), `ENOTDIR`, `EISDIR` e `ENOTEMPTY`. Renomear para outro nome do mesmo arquivo não faz nada e dá sucesso (menos com `NOREPLACE`, abaixo).
- `link`: `EPERM` para diretório, arquivo imutável ou só-acréscimo, e diretório imutável.
- Criação: dono é o do chamador; o grupo é o do chamador, ou o do diretório se ele tem setgid (ou com a opção `VIBEFS_VFS_BSDGROUPS`); diretório novo em diretório setgid herda o setgid; o setgid sai do modo se o criador não é superusuário nem está no grupo do arquivo; a flag `CIO` do diretório é herdada. Nada se cria em diretório imutável; em só-acréscimo se acrescenta. `mknod` aceita arquivo comum, FIFO e socket; dispositivo só para o superusuário (`EPERM`); outros tipos `EINVAL`.

**Atributos (`vibefs_vfs_setattr`).** `chmod`, `chown`, tempos, `truncate` e flags numa chamada só; tudo é verificado antes de mudar algo, sob a trava do inode (`vibefs_ic_modify`, abaixo), então a leitura do dono e a escrita do modo nunca se separam. Com tamanho, a decisão é tomada sob as travas do arquivo (`vibefs_ic_truncate_modify`: `ic_io` exclusivo, depois `ic_lock`), de modo que um `chflags` concorrente não passa entre a verificação e o corte; os demais atributos são gravados antes de os dados serem cortados (os tempos explícitos, depois, para vencerem o mtime do corte). Um erro antes do corte deixa o tamanho como estava; só a gravação final dos tempos pode falhar com o tamanho já mudado.

- `chmod`, `chown` e flags: dono ou superusuário (`EPERM`). Trocar o uid: só o superusuário. Trocar o gid: o dono, para um grupo a que pertence. Quem não é do grupo do arquivo perde o setgid ao fazer `chmod`; `chown` e `truncate` de quem não é superusuário limpam setuid e setgid (não em diretórios). Se `chmod` e `truncate` vêm juntos, vale o modo pedido.
- Tempos: explícitos só do dono (`EPERM`); "agora" também com permissão de escrita (`EACCES`).
- `truncate`: arquivo comum (`EISDIR` para diretório, `EINVAL` para os outros), permissão de escrita, tamanho até 2^63-1 (`EFBIG`).
- Arquivo imutável ou só-acréscimo (flag de usuário ou de sistema) não aceita nada além de mudar as flags. As flags `SF_*` só o superusuário muda, e com `SF_IMMUTABLE` ou `SF_APPEND` ligada só o superusuário muda qualquer flag. Bit desconhecido é `EINVAL`. O bit sticky em arquivo que não é diretório fica como foi dado.

**Dados.** `vibefs_vfs_read` e `vibefs_vfs_write` aceitam leitura e escrita curtas (se alguns bytes foram feitos antes de um erro, volta 0 e `*done` diz quantos). Deslocamento negativo é `EINVAL`; escrever além de 2^63-1, `EFBIG`; ler depois do fim, 0 bytes. Escrita limpa setuid e setgid de quem não é superusuário (só se escreveu algo). O modo acréscimo (`O_APPEND` na abertura, ou `VIBEFS_IO_APPEND` na chamada) ignora o deslocamento e escreve no fim; o tamanho é lido sob `ic_io` e `ic_lock` por `vibefs_ic_append`, então acréscimos concorrentes nunca se sobrepõem. Escrever com deslocamento num arquivo só-acréscimo é `EPERM`. Não há `fsync` por arquivo na fase 1 (sem journal): `vibefs_vfs_fsync` faz o mesmo que `vibefs_vfs_sync`, que grava tudo o que a montagem tem em memória.

**Tempos de acesso.** Por padrão `relatime`: a leitura (de dados, de diretório e de link) atualiza o atime se ele é menor ou igual ao mtime ou ao ctime, ou se tem 24 horas ou mais. As opções `VIBEFS_VFS_NOATIME` (nunca) e `VIBEFS_VFS_STRICTATIME` (sempre) mudam isso. Montagem só leitura, ou que ficou só leitura, não atualiza. Um erro ao gravar o atime não é erro da leitura.

**Limites.** Nome de 1 a 255 bytes (`EINVAL` para vazio, `ENAMETOOLONG` para mais), caminho de link até 4096 bytes, tamanho de arquivo até 2^63-1 (`EFBIG`), links por inode (`EMLINK`), `EXDEV` entre subvolumes. O tamanho de um diretório que o `stat` mostra é 4096 por nó da árvore, no mínimo 4096; `va_blocks` é em unidades de 512 bytes.

**Identificador NFS.** `vibefs_vfs_fh_make` produz 20 bytes, little-endian: inode (8), geração (8) e subvolume (4). `vibefs_vfs_fh_get` devolve `ESTALE` para tamanho errado, outro subvolume, geração diferente, inode livre ou arquivo sem links; inode danificado dá `EIO`. `vibefs_vfs_vget` (pelo número, sem geração) dá `ENOENT` para inode livre ou de outro subvolume.

**Erros.** Tudo o que sai da camada passa por `vibefs_vfs_errno`: `ENXIO` (disco que não está lá), `ENODEV` e `EBADMSG` (metadado danificado) viram `EIO`, para o SO nunca ver um errno que as chamadas do POSIX não têm; os demais seguem como são (`ENOSPC`, `ESTALE` etc.).

**Espaço (`vibefs_vfs_statvfs`).** Unidade de 4 KiB (`frsize`); `bsize` é o bloco de dados. `blocks` é a soma das regiões ativas; `bfree` é o livre do alocador mais os blocos que esperam o próximo `sync` (que o alocador devolve quando precisa), limitado a `blocks`; `bavail` é `bfree` menos a reserva do alocador (ver "Política do alocador"), ou 0. Não há número fixo de inodes (nascem sob demanda, R05): `files`, `ffree` e `favail` são os inodes livres dos grupos que existem mais o que os blocos livres ainda comportariam, e nada é contado como usado. `fsid` são os 8 primeiros bytes do UUID dos metadados. Montagem só leitura lê os cabeçalhos das regiões pelo cache. O estado só leitura aparece como `VIBEFS_VS_RDONLY`.

**Disco que sai (R30).**

- Estado: um campo da montagem guarda o errno da primeira causa (`vibefs_vfs_failed`, 0 se tudo vai bem; `vibefs_vfs_rdonly` diz se a montagem está só leitura por opção ou por falha). Depois da falha, toda operação que muda algo devolve `EROFS` antes de qualquer E/S, mesmo as que não mudariam nada (`chmod`, `truncate`, abrir para escrita, `access` com escrita). Leituras, buscas e listagens continuam, com o que está no disco e no cache.
- Disparo: a camada de SO chama `vibefs_vfs_fail(v, errno)` quando o dispositivo diz que sumiu (por exemplo, `ENXIO` ou `ENODEV` vindos do driver, ou o evento de remoção do disco). A própria camada dispara quando uma operação que muda algo, ou `vibefs_vfs_sync`, falha com `EIO`, `ENXIO` ou `ENODEV`, e quando qualquer operação, até uma leitura, falha com `ENXIO` ou `ENODEV`. `EIO` numa leitura não dispara (pode ser só um setor ruim), nem `EBADMSG` (dano de conteúdo, não de disco).
- O que já foi confirmado não se perde: a falha não congela o cache. A thread de gravação, o `sync` e a desmontagem continuam tentando gravar o que está nele; o que não for gravado fica sujo, como já era (ver "Cache de metadados"). Se o disco voltar, o próximo `sync` termina o trabalho.
- Volta ao normal: nada é gravado no disco sobre o estado, e a remontagem começa limpa. Se a desmontagem não conseguiu gravar (devolve o erro, e a camada é liberada de qualquer forma), os rótulos ficam sujos: a montagem de gravação exige o `vibefsdebug check` e `-f` (ver "Montagem e desmontagem"), e a só leitura funciona. O que um `sync` confirmou antes da falha está no disco depois da remontagem.
- A camada de SO deve, ao receber `EROFS` de operação sobre montagem de gravação, devolver o erro ao chamador sem tentar de novo, e não tentar remontar sozinha.

**Acréscimos feitos para o driver FUSE.**

- `vibefs_vfs_seek` (`SEEK_DATA` e `SEEK_HOLE`, sobre `vibefs_ic_seek` em `vibefs_file.c`): extent não escrito conta como dado (foi alocado), extent além do fim do arquivo não é dado, arquivo inline é todo dado, e o fim do arquivo é um buraco. Sem resposta (deslocamento no fim ou além, ou sem mais dados), a camada devolve `ENXIO` sem tratá-lo como falha de disco (o `ENXIO` de `done()` dispara o R30; este é o `ENXIO` do POSIX para `lseek`).
- `vibefs_vfs_rename2` com `VIBEFS_RENAME_NOREPLACE`: `EEXIST` se o destino existe, mesmo sendo o mesmo arquivo ou o mesmo nome (como o Linux). A flag é testada na camada de diretórios (`vibefs_dir_rename_gf`), depois de achar o destino e antes do atalho "mesmo arquivo" e da guarda; `vibefs_dir_rename_g` passa flags 0. `VIBEFS_RENAME_EXCHANGE` e qualquer outra flag dão `EINVAL`, antes de qualquer outra verificação.
- `vibefs_vfs_fsetattr`: `setattr` por um arquivo aberto, como o `ftruncate`. Um corte feito por um arquivo aberto para escrita não pede permissão de escrita de novo (o `open` já a conferiu); é o que permite `open(O_CREAT|O_TRUNC, 0444)` e o `ftruncate` depois de um `chmod 0`.
- `vibefs_vfs_vfile_reserve`, `vibefs_vfs_vfile_release` e `vibefs_vfs_open_reserved`: a memória do arquivo aberto tomada antes, para o driver abrir o arquivo que acabou de criar sem poder falhar por falta de memória com o arquivo já criado (o `open` normal é `vibefs_vfs_open`, que aloca ele mesmo).
- `VIBEFS_OPEN_CREATED`: ao abrir o arquivo que acabou de ser criado pelo mesmo `open(2)`, os bits de permissão não valem (modo 0444 abre para escrita). O teste de montagem só leitura continua valendo, e a flag não fica nas flags do arquivo aberto.

### Troca de modo de uma montagem (`vibefs_vfs_remount`)

`vibefs_vfs_remount(v, rdonly, flags, msg, msglen)` passa um sistema de arquivos montado de leitura e escrita para só leitura e de volta, sem desmontar. Pedir o modo em que já está não faz nada e não grava nada.

**Porta.** Toda operação que alcança o alocador, a thread de gravação ou o modo (ler e escrever dados, nomes, atributos, `put` de nó, `sync`, `statvfs`) entra por uma porta em `vibefs_vfs`: sob `vv_lock`, conta-se em `vv_ops` e, se há troca em curso (`vv_switching`), espera na variável de condição. A troca serializa com outras trocas, fecha a porta, espera `vv_ops` chegar a zero e só então chama `vibefs_mount_remount`; ao fim reabre a porta. Assim nenhuma operação vê a troca pela metade, e uma que chega durante ela espera e depois recebe `EROFS` (de leitura e escrita para só leitura) ou passa (no sentido inverso). `getattr`, `access`, `fh_make`, `seek` e `ino` não passam pela porta; leem o modo por `vibefs_mount_rdonly`. `root`, `vget` e `fh_get` passam: o `put` de um nó de outra subvolume (ou o `put` que apaga um inode já removido) usa o alocador. A função que o `readdir` chama (`fn`) roda dentro da porta e não pode chamar operação nenhuma nem fazer algo que chegue a uma (no NetBSD, `uiomove` pode dar falta de página num mapa de arquivo do mesmo sistema de arquivos): o driver do NetBSD monta as entradas num buffer do kernel (até 32 KiB) dentro da operação e só depois da porta faz o `uiomove`. As operações que chamam outras (`lookup` e `release`, `rename` e `rename2`, `fsync` e `sync`) entram uma vez só e usam as versões internas, porque a porta não é reentrante. `vibefs_vfs_unmount` devolve `EBUSY` enquanto há troca.

**Ordem de travas.** Porta (`vv_lock`, solta antes de qualquer outra) → `mnt_grow_lock` (a troca e o `vibefs_mount_grow` se excluem) → travas de nomes e de inodes → `mnt_label_lock` → soma, região e pendências do alocador → travas do cache. `mnt_fail_lock` é folha. `mnt_rdonly` só é escrito sob `mnt_fail_lock` e lido por `vibefs_mount_rdonly`. Nenhuma trava nova além da porta.

**Leitura e escrita para só leitura.** (1) Para a thread de gravação e sincroniza tudo: libera os blocos pendentes, grava o resumo de espaço livre e todos os blocos sujos, repetindo enquanto o `sync` ainda soltar blocos, como na desmontagem; nós sem link que só estavam abertos são recolhidos (`reap`) só se não há nenhum nó em memória. (2) O cache passa a só leitura (`EBUSY` se ainda há bloco sujo). (3) Grava os rótulos limpos, com geração +1, como na desmontagem. (4) Só se os rótulos foram gravados: para o batimento, marca o modo, solta o alocador e o desliga do contexto de inodes. Se a gravação dos rótulos falha, volta ao que era: geração antiga, rótulos sujos de novo, cache gravável, thread de gravação ligada; se nem os rótulos sujos voltam a ser gravados, o estado dos discos é desconhecido e o sistema de arquivos fica com falha (só leitura até a próxima montagem). A troca nunca deixa rótulos limpos com um alocador que ainda grava. Erro de E/S em qualquer passo devolve `EIO` e deixa a montagem como estava, ou com falha como dito.

**Só leitura para leitura e escrita.** Recusa com `EROFS`: montagem degradada ou com disco faltando; falha de execução (R30); bits `ro_compat` desconhecidos; marca de congelamento (`freeze`). Antes de gravar, relê o rótulo de cada disco e compara versão, estado, contagem de montagens, `freeze_id` e UUID com o que a montagem leu: diferente, outra máquina mexeu e devolve `EBUSY`. Estado não limpo sem `force` devolve `EROFS` (e `EBUSY` se o batimento de outra máquina está vivo, em `MULTIHOST`); com `force` segue como numa montagem forçada. Depois o mesmo caminho da montagem de gravação: rótulos sujos com geração +1, batimento, recuperação da cópia dupla da região 0, alocador (recontado se o estado não era limpo), contexto de inodes, thread de gravação e recolhimento de órfãos (falha aqui não é fatal). Se algo falha, desfaz na ordem inversa e põe os rótulos como estavam (sujos se a montagem era sobre estado sujo, limpos senão); se não consegue pôr os rótulos de volta, o sistema de arquivos fica com falha.

**Arquivos abertos.** O núcleo não sabe quem abriu para escrita; quem decide é a camada do SO (NetBSD: abaixo). Nós e arquivos abertos sobrevivem às trocas. Um arquivo apagado e ainda aberto continua legível em só leitura; se o último `close` vem em só leitura, o espaço dele fica como órfão no disco e é recolhido na próxima montagem de gravação (ou na próxima troca para leitura e escrita).

**FUSE.** O kernel do Linux trata `mount -o remount,ro` de um sistema FUSE só como sincronizar e marcar o superbloco (`fuse_reconfigure`); o daemon não é avisado. Assim a troca de modo do núcleo não é chamada: o kernel recusa as escritas, o daemon continua em leitura e escrita e os rótulos ficam sujos até a desmontagem. `remount,rw` desfaz só a marca do kernel. É uma limitação do FUSE, registrada; passar a troca ao daemon exigiria um comando no canal de controle (`vibefsctl`), que fica para depois.

### Driver FUSE (`os/fuse/`, `tools/mount/`)

Usa o libfuse 3 de baixo nível (`FUSE_USE_VERSION 35`), ligado dinamicamente (a licença do libfuse é LGPL, e o código do Vibe FS não copia nada dele nem do Linux). O driver traduz cada operação do kernel para uma chamada de `vibefs_vfs`; não decide nada de POSIX por conta própria. O `default_permissions` fica desligado: quem confere as permissões é o núcleo. Os arquivos são `vibefs_fnode.[ch]` (tabela de nós), `vibefs_fuse.[ch]` (as operações) e `tools/mount/mount_vibefs.c` (a ferramenta). A tabela de nós não usa o libfuse e compila e é testada em qualquer sistema (`tests/test_fnode.c`, em `make test`); o resto só em `make fuse`.

**Nós.** O nó da raiz é `FUSE_ROOT_ID` (1); os demais usam o número do inode como id (nunca 1, porque o bloco 0 de uma região é o cabeçalho). Uma tabela mantém uma referência `vibefs_ic` por nó com contagem de `lookup` maior que zero. `forget` diminui a contagem e, em zero, solta a referência (e um arquivo apagado é liberado). A raiz nunca sai. A trava da tabela é folha: nunca é segura numa chamada ao `vibefs_vfs`; fica abaixo de todas as outras na ordem (soma → região → pendências → travas do cache → tabela). Cada `lookup`, `create`, `mkdir`, `symlink`, `mknod`, `link` e cada entrada de `readdirplus` (menos `.` e `..`) conta um; se a resposta falha, o driver devolve a contagem. `forget` de nó desconhecido ou com contagem maior que a existente só registra um aviso.

**Memória reservada antes da mudança.** Uma operação que muda o sistema de arquivos (`mknod`, `mkdir`, `symlink`, `link`, `create`) nunca responde `ENOMEM` depois de a mudança estar feita: o chamador veria um erro para algo que aconteceu (um `mkdir` com erro que deixa o diretório criado, e um `EEXIST` na tentativa seguinte; um `link` que sobe a contagem de links e responde erro). O driver aloca antes, ainda sem ter mudado nada, a memória do nó (`vibefs_fnode_reserve`) e, no `create`, também a do handle e a do arquivo aberto (`vibefs_vfs_vfile_reserve` e `vibefs_vfs_open_reserved`); `vibefs_ftab_adopt` recebe a memória do nó e então só pode falhar com `EOVERFLOW` (2^64 lookups do mesmo nó). Se a operação falha, a memória volta. `lookup` e `readdirplus` não mudam nada e alocam na hora; sem memória, o `lookup` responde `ENOMEM` e a entrada do `readdirplus` vai sem nó (o kernel pergunta depois).

**Gancho de exportação (NFS).** Com a opção `export`, um id que a tabela não conhece vira um inode pelo `vibefs_vfs_vget`, com uma referência que só vale para a requisição; o inode não entra na tabela. O kernel só manda `forget` de nó que contou (`lookup`, `create` etc.), então um nó de contagem 0 na tabela nunca sairia: um `getattr`, `read` ou `write` por file handle, sem `lookup` de `.` depois, o manteria até a desmontagem, e com ele o inode e, se o arquivo fosse apagado, seus blocos. O `lookup` de `.` que o kernel faz em seguida (quando o handle é bom) adota o inode e conta. Se o `vibefs_vfs_vget` devolve outro inode que o pedido, é `ESTALE`. Sem a opção, o id desconhecido dá `ESTALE`. O número do inode da raiz como id também dá `ESTALE`. A verificação da geração do identificador NFS (`vibefs_vfs_fh_get`) é do cliente do `export`, não do driver.

**Credenciais.** Vêm de `fuse_req_ctx` (uid, gid) e dos grupos suplementares de `fuse_req_getgroups` (lê o `/proc` do processo que chamou). Se os grupos não podem ser lidos, a requisição dá `EIO`, em vez de seguir com menos grupos que os do chamador. `read`, `write` e as outras operações por arquivo aberto não consultam os grupos (a permissão foi dada no `open`). uid 0 é `vc_super`. O `umask` já vem aplicado pelo kernel.

**Operações.** `init`, `lookup`, `forget`, `forget_multi`, `getattr`, `setattr`, `readlink`, `mknod`, `mkdir`, `unlink`, `rmdir`, `symlink`, `rename`, `link`, `open`, `create`, `read`, `write`, `flush`, `release`, `fsync`, `opendir`, `readdir`, `readdirplus`, `releasedir`, `fsyncdir`, `statfs`, `access`, `fallocate` e `lseek`.

- `open`/`create`: o modo de acesso chega à camada como veio (`O_RDONLY` só lê, `O_WRONLY` só escreve, `O_RDWR` os dois), de modo que um arquivo 0200 abre para escrita e um 0400 só para leitura. `O_DIRECT` liga o `direct_io`; sem ele, `keep_cache` (o daemon é o único que escreve). `O_APPEND` vira `VIBEFS_OPEN_APPEND`. `O_TRUNC` é feito pelo `open` (o libfuse pede `FUSE_CAP_ATOMIC_O_TRUNC`) com `vibefs_vfs_fsetattr` e o arquivo recém-aberto; sem isso, o corte se perderia, porque o kernel espera que o daemon o faça. `create` sobre um nome que alguém criou entre o `lookup` e o `create` abre o que existe, se não há `O_EXCL`.
- `setattr` aceita modo, uid, gid, tamanho, atime e mtime (com "agora"); usa o arquivo aberto quando o kernel passa `fh`.
- `rename`: `RENAME_NOREPLACE` passa; `RENAME_EXCHANGE` e outras flags dão `EINVAL`.
- `fallocate`: modo 0, `FALLOC_FL_KEEP_SIZE` e `FALLOC_FL_PUNCH_HOLE`; os outros (zerar, colapsar) dão `EOPNOTSUPP`.
- `lseek`: `SEEK_DATA` e `SEEK_HOLE` por `vibefs_vfs_seek`; os outros `whence` o kernel resolve sozinho.
- `readdir`: o deslocamento de cada entrada é o cookie dela na camada de diretórios, que cabe num `off_t` positivo (bit 63 sempre 0) e é estável quando entradas entram e saem; o kernel retoma de onde parou, sem estado no handle (que é um `vibefs_vfile` aberto para leitura).
- `flush` não faz nada (o kernel o chama por outro processo e a cada `close`); `fsync` e `fsyncdir` chamam `vibefs_vfs_fsync`, que grava tudo (sem journal, não há `fsync` por arquivo). O erro do `vibefs_vfs_fsync` chega a quem chamou (`EIO` se o disco recusa a gravação): um `fsync` que responde 0 com a gravação perdida faria um banco de dados ou um editor acreditar que os dados estão no disco.
- `read` e `write` devolvem a contagem curta quando alguns bytes foram feitos antes do erro (o erro vem na chamada seguinte), e o erro só quando nenhum byte foi feito; é o que o `write(2)` do chamador espera num disco cheio (`ENOSPC` depois de uma escrita curta). Pela regra da camada abaixo (volta 0 com `*done` curto), o caso de erro com bytes feitos é uma defesa que o núcleo hoje não produz.
- `statfs` vem de `vibefs_vfs_statvfs`. Tempos de validade de atributos e nomes: 1 segundo (`attr_timeout`, `entry_timeout`); nome que não existe também vai para o cache do kernel (entrada com inode 0). `max_write` de 1 MiB.

**Cache de escrita do kernel desligado (`writeback_cache`).** Com ele, o kernel passa a ser dono de tamanho e tempos, grava depois e por outro processo (o `flush` não teria as credenciais de quem escreveu), abre `O_WRONLY` como `O_RDWR` e entrega erros e deslocamentos atrasados. Ficou desligado; o `O_APPEND` e os erros chegam a quem chamou. O page cache de leitura continua ligado.

**Falha de disco (R30).** A camada dispara `vibefs_vfs_fail` sozinha quando uma operação falha com `EIO`, `ENXIO` ou `ENODEV` (regras acima); depois disso toda mudança dá `EROFS`, e o driver só repassa o erro, sem tentar remontar. O sinal `SIGUSR1` chama `vibefs_vfs_fail(EIO)`, para os testes provocarem a falha sem um disco que falhe de verdade.

**Fora desta versão.** `copy_file_range` (o kernel cai em ler e escrever), atributos estendidos e ACLs (`ENOSYS`/`EOPNOTSUPP`), `ioctl` e `chattr` (flags `FS_IOC_*`), travas feitas pelo daemon (as travas `flock` e `fcntl` funcionam, locais ao kernel), `RENAME_EXCHANGE` e o cache de escrita do kernel.

**Sinais e estado compartilhado do `mount_vibefs`.** A thread de sinais e as threads de requisição só são criadas depois de o sistema de arquivos estar montado e de o gancho de log estar definido (`vibefs_user_log_hook`); `SIGUSR1` e os demais sinais ficam bloqueados, pendentes, até a thread de sinais existir. Assim `s_vfs` e o gancho são escritos antes de toda thread que os lê, sem trava nem atômico (a criação da thread ordena as escritas). Toda falha depois do mount do núcleo (memória, argumentos do libfuse, sessão, thread de sinais) fecha o driver e desmonta o sistema de arquivos (rótulos limpos, pois nada foi escrito) antes de sair. O daemon ignora `SIGXFSZ`: um limite de tamanho de arquivo atingido pela gravação no disco é um erro de E/S (`EFBIG`) que a camada trata, não motivo para o processo morrer.

**`mount_vibefs`.** `mount_vibefs [-dfhr] [-o opções] disco... ponto`: monta imagens (um ou vários discos, em qualquer ordem). Opções: `ro`, `rw`, `degraded`, `force`, `noatime`, `relatime`, `strictatime`, `bsdgroups`, `allow_other`, `allow_root`, `foreground`, `debug`, `export`, `cache=MiB`, `subvol=N`, `sector=N`, `attr_timeout=S`, `entry_timeout=S` e `threads=N`; `nosuid`, `nodev`, `noexec`, `suid`, `dev` e `exec` vão para o kernel, e `defaults`, `auto`, `nofail`, `user` e `_netdev` são aceitas e ignoradas. `allow_other` exige `user_allow_other` no `/etc/fuse.conf` para quem não é root.

- Por padrão, vira daemon (`fork` antes de montar o sistema de arquivos): o processo pai espera, por um pipe, um byte de resultado seguido da mensagem de erro, então o código de saída é o da montagem (0 sucesso, 1 erro de montagem, 2 uso). O filho redireciona a entrada e saída para `/dev/null` e registra mensagens no syslog (`vibefs_user_log_hook` da camada de SO).
- Ordem: abre os discos, vira daemon, `vibefs_vfs_mount`, inicia o driver, monta no kernel, sobe as threads. Ao sair, junta as threads, desmonta no kernel, fecha os arquivos abertos e a tabela de nós e chama `vibefs_vfs_unmount` (com `EBUSY`, tenta de novo com força).
- Os sinais são bloqueados antes de criar qualquer thread, e uma thread própria espera por eles com `sigwait`: `SIGINT`, `SIGTERM` e `SIGHUP` terminam de forma limpa (desmontam); `SIGUSR1` é o gancho de falha acima. O laço de requisições é próprio (`poll` no descritor do FUSE e num pipe de despertar, depois `fuse_session_receive_buf` e `fuse_session_process_buf`) e não o `fuse_session_loop_mt`, que cancela threads. `fusermount3 -u` termina o daemon da mesma forma.
- Vários threads de requisição; as travas são as do núcleo, e o driver não guarda estado entre requisições além da tabela de nós e da lista de handles abertos (cada uma com uma trava folha).

**Ambiente conferido (WSL2).** `/dev/fuse` existe e é gravável por todos, o `fusermount3` é setuid, o libfuse 3.18.2 e seus cabeçalhos estão instalados (com `pkg-config` e gcc), e `fuse` aparece em `/proc/filesystems`. Nada foi instalado. Faltam `pjdfstest`, `fsx` e `fsstress` (o repositório traz um `fsx` e um programa de stress próprios, abaixo); `user_allow_other` está comentado no `/etc/fuse.conf`, então os testes não usam `allow_other`. Imagens e pontos de montagem ficam em `/tmp` (sistema de arquivos nativo do WSL), não em `/mnt/c`. O gcc do WSL às vezes dá erro interno do compilador (`cc1`) em arquivos aleatórios; repetir o `make` resolve.

### Pontos do VFS do NetBSD

- vfsops: `mount`, `unmount`, `statvfs`, `sync`, `vget`, e `fhtovp`/`vptofh` para NFS. O identificador tem 20 bytes: inode (8), geração (8), subvolume (4); no driver NetBSD vai dentro de um `struct fid` de 24 bytes (ver "Driver NetBSD").
- vnodeops: conjunto POSIX completo, `VOP_FALLOCATE`, `chflags`, travas via `lf_advlock`. `VOP_FDISCARD` fura buraco.
- Vários discos: um arquivo pode ter extents em discos diferentes. Plano A: `VOP_BMAP` devolve o vnode do disco certo para cada trecho. Plano B: rotina de estratégia própria que divide e despacha a E/S por disco, como ccd e LVM. Precisa ser conferido no código do genfs.
- Alvo: NetBSD 11 (11.1 na VM de desenvolvimento), branch `netbsd-11`.

### Driver NetBSD (`os/netbsd/`)

A camada de SO do NetBSD (`vibefs_os_nb.c`), as `vfsops` (`vibefs_vfsops.c`) e as `vnodeops` (`vibefs_vnops.c`) compilam o mesmo núcleo como módulo rump (`librumpfs_vibefs`) e como módulo do kernel (`vibefs.kmod`, `os/netbsd/vibefs_kmod/`): são os mesmos arquivos, só o Makefile muda. Escrito contra as APIs do NetBSD 11.1 (fontes em `/usr/src`), sem código de outro sistema. O que vale:

- **Argumentos de montagem.** `struct vibefs_args` (`os/netbsd/uapi/vibefs_args.h`, `MOUNT_VIBEFS`): versão, flags (`degraded`, `force`, `sysvgroups`), vetor de caminhos dos discos (`va_devs`, `va_ndevs`, até 64), subvolume, cache em MiB e tamanho de setor. O kernel copia os caminhos com `copyin` e abre cada disco com `namei` e `VOP_OPEN` (bloco ou arquivo regular; recusa disco com sistema de arquivos montado em cima e confere `KAUTH_SYSTEM_MOUNT_DEVICE`). Dispositivo sem `DIOCGSECTORSIZE` (o `rumpblk`) usa `va_sector` ou 512.
- **`mount_vibefs` (NetBSD).** Lê as opções (`-o ro`, `noatime`, `relatime`, `degraded`, `force`, `sysvgroups`, `noscan`, `dev=`, `cache=`, `subvol=`, `sector=` e as do `mount(8)`), faz a varredura do R25 quando recebe um disco só (candidatos de `hw.disknames`, `vibefs_scan`; imagem em arquivo não é expandida) e chama `mount(2)`. O código de opções é o mesmo do `rump_vibefs`.
- **`rump_vibefs`.** Como o `rump_ffs`: `rump_vibefs [-o opções] disco... dir`, aceita imagem em arquivo. O `p2k_init` põe o processo em segundo plano e só depois sobe o rump (um rump não sobrevive a `fork`), então os discos de índice 1 em diante são registrados como `etfs` depois dele e antes de `p2k_setup_diskfs`; o primeiro registra o próprio `ukfs`. Com a biblioteca estática o módulo não é ligado (o construtor do `MODULE()` é descartado): usa-se a biblioteca compartilhada (`LD_LIBRARY_PATH`).
- **Grupos.** No NetBSD vale a semântica BSD (o grupo do arquivo novo é o do diretório) por padrão; `-o sysvgroups` pede a do System V.
- **Tempos.** `atime` estrito por padrão; `MNT_NOATIME` desliga e `MNT_RELATIME` liga o `relatime` do núcleo.
- **Vnodes.** `vcache` com o número do inode como chave; `vfs_loadvnode` chama `vibefs_vfs_vget`. `v_tag` é `VT_NON`. Cada vnode guarda (`struct vibefs_node`) a referência do inode e dois arquivos abertos do núcleo, de leitura e de escrita, abertos na primeira vez com a credencial do superusuário (as verificações de permissão são do núcleo, em `VOP_ACCESS` e nas operações de nome; o `VOP_OPEN` só aplica a regra do só-acréscimo) e fechados no `reclaim`: quando uma mudança de flags obriga a abrir de novo o arquivo de escrita (só-acréscimo), o antigo vai para uma lista do nó (`vn_old`) e só é fechado no `reclaim`, porque o escritor de páginas usa o arquivo sem a trava do vnode. Trava `vn_iolock`, folha por nó, protege os dois ponteiros e a lista e fica acima das travas do núcleo na ordem (travas do VFS → `nm_namelock` → `vn_iolock` → soma → região → pendências → cache); é segurada durante o `vibefs_vfs_open`. A trava `nm_namelock` (leitura e escrita, uma por montagem) protege os nomes: `lookup`, `create`, `mkdir`, `mknod`, `symlink`, `link`, `remove` e `rmdir` a seguram compartilhada durante a chamada ao núcleo e a atualização do cache de nomes; `rename` a segura exclusiva, olha de novo os dois nomes (se são o mesmo arquivo, se é diretório) e só então decide e executa, e faz o `cache_purge` antes de soltá-la, de modo que um `lookup` concorrente nunca põe no cache um nome que o `rename` acabou de mover, e a regra BSD de dois nomes do mesmo arquivo age sobre o que os nomes são de fato. Nada que espere por trava de vnode é chamado com ela. Não se usa `kauth` para autorizar operações em vnodes, só para o `MOUNT_DEVICE`: o resultado de permissões é o do núcleo, igual ao FUSE (exceção: `link` pergunta ao `kauth` pelo `fs.hardlink.otheruser` do sistema).
- **Caminho de dados.** `read`, `write` e `mmap` passam pelas páginas do UBC; a `getpages` própria lê pelo núcleo, a `putpages` é a do `genfs` e a `gop_write` é própria e grava por trás (ver "Caminho de escrita com cache"). Os deslocamentos são com sinal: um trecho que passaria de 2^63-1 é cortado no máximo (`EFBIG` se começa nele), e um intervalo cuja soma ou arredondamento estouraria vai "até o fim do arquivo" para o `VOP_PUTPAGES`. Um truncamento ao tamanho que o arquivo já tem muda `mtime` e `ctime` (como o `O_TRUNC` de um arquivo vazio manda). O tratamento de vários discos no `genfs` continua fora: o envio é por `vibefs_dev`, não por `VOP_STRATEGY`.
- **Nomes e outras diferenças do NetBSD.** `rename` de dois nomes do mesmo arquivo remove o nome antigo (regra BSD; o núcleo, como o POSIX, não faria nada); `symlink` com alvo vazio dá `ENAMETOOLONG`; o link simbólico nasce com `0777` menos a `umask`, como no FFS (o FUSE e o resto do núcleo usam `0777`, como no Linux); `readdir` devolve cookies; `RLIMIT_FSIZE` é do VFS genérico. Escrita curta depois de gravar alguns bytes devolve sucesso com o que foi gravado.
- **`posix_fallocate` e furar buraco.** `VOP_FALLOCATE` chama `vibefs_vfs_fallocate` (extents não escritos, sem gravar zeros) e atualiza `v_size` se o arquivo cresceu. `VOP_FDISCARD` (`fdiscard`) grava e descarta as páginas do trecho, fura o buraco no núcleo e descarta de novo as páginas, sem gravá-las. `-o discard` liga o TRIM.
- **`sync`.** O `vfs_sync` percorre os vnodes gravando as páginas (`FSYNC_LAZY`) e chama `vibefs_vfs_sync`, menos com `MNT_LAZY`; o `VOP_FSYNC` faz o mesmo para um vnode, exceto `FSYNC_LAZY` e `FSYNC_RECLAIM`.
- **Identificador NFS.** 24 bytes: tamanho, reservado e o handle de 20 bytes do núcleo; o `fhtovp` confere a geração.
- **Atualização de montagem.** `MNT_UPDATE` troca o modo por `vibefs_vfs_remount` (ver "Troca de modo de uma montagem"); o driver marca `IMNT_CAN_RWTORO`. Para só leitura: marca `nm_remounting`, que faz `vibefs_open` recusar com `EBUSY` qualquer abertura para escrita de arquivo regular durante a troca; `vflush(WRITECLOSE)` (com `FORCECLOSE` se `MNT_FORCE`) grava cada arquivo e devolve `EBUSY` se há arquivo aberto para escrita ou apagado e aberto, como o ffs; depois a troca do núcleo. Para leitura e escrita: `EROFS` se a montagem é degradada, reabre cada dispositivo para escrita (`vibefs_nbdev_writable`, com `kauth`) e chama a troca. Os vnodes de `vibefs` não usam `fstrans`, então o `vfs_suspend` do `mount_update` não detém uma escrita que já passou do `open`; ela é detida pela porta do núcleo, que a espera e depois recusa as seguintes com `EROFS`. O `v_writecount` só sobe depois que `VOP_OPEN` volta, então um `open` que passou da checagem de `nm_remounting` antes de ela ser marcada não aparece em `vflush`: por isso `vibefs_open` conta a abertura para escrita em `nm_wopen` (e em `vn_wopen`, por nó) antes de ler `nm_remounting`, `vibefs_close` desconta, o `reclaim` desconta o que sobrou de um nó morto à força, e a troca marca `nm_remounting`, faz uma barreira, roda `vflush` e devolve `EBUSY` se `nm_wopen` não é zero. Com as barreiras dos dois lados, o `open` que passa da bandeira é visto pela contagem. O `GETARGS` funciona. O canal de controle do `vibefsctl` no NetBSD (ioctl) ainda não existe.
- **Canal de controle do módulo (`sysctl vfs.vibefs.ctl`).** O que o socket faz nos daemons, o módulo faz por uma chamada de `sysctl(3)` que escreve o pedido e lê a resposta na mesma `struct vibefs_kctl` (`core/vibefs_kctl.h`): `GROW` (até 16 caminhos de discos novos; sem nenhum, procura disco que cresceu), `REMOVE` (caminho do disco ou `#N`), `SVCREATE`, `SVDELETE`, `SVLIST`. A montagem é achada pelo `f_fsidx` e fica ocupada (não desmonta) enquanto o pedido roda; tudo que muda o sistema exige o privilégio de atualizar montagem (`KAUTH_REQ_SYSTEM_MOUNT_UPDATE`), só a lista de subvolumes é aberta. O módulo abre os discos novos com `vibefs_nbdev_open` (a mesma marca de "um sistema por disco" da montagem), chama `vibefs_mount_grow` e `vibefs_mount_remove` do núcleo e guarda no `nm_devs` só os dispositivos que o núcleo ficou (`vibefs_mount_has_dev`); `nm_ctllock` ordena isso com o `MNT_UPDATE`. Para isso `vibefs_ctl.c` entra no módulo (menos `vibefs_scan` e `vibefs_recreate`, só de espaço de usuário, atrás de `VIBEFS_KERNEL`), e os blocos grandes de `vibefs_mount_grow` (rótulo lido, as duas cópias da descrição crítica) saíram da pilha para o monte, por causa do limite de 2048 bytes por função. O `vibefsctl` usa o canal quando o ponto de montagem não tem socket e é montagem `vibefs` do NetBSD; `test_kmod_vibefs.sh` cobre subvolumes, grow, remoção do primeiro disco, remontagem só com o segundo e montagem por nome.
- **Módulo do kernel (`vibefs.kmod`).** `MODULE(MODULE_CLASS_VFS, vibefs, NULL)`: o `INIT` faz `vfs_attach` e cria a árvore `vfs.vibefs`; o `FINI` faz `vfs_detach` (recusado com `EBUSY` se há montagem), desfaz a árvore e, se sobrou vnode ou memória do módulo, avisa com `printf`. Compila contra `/usr/src/sys` com `bsd.kmodule.mk`, fora da árvore (`MAKEOBJDIR`). A camada de SO usa só `kmem`, `mutex`, `rwlock`, `cv`, `kthread`, `cprng` e `nanotime`, que são as mesmas do rump; não havia nada só-rump a trocar. `sysctl vfs.vibefs.mounts`, `.vnodes` e `.kmem` (só leitura) contam montagens, vnodes e bytes alocados pelo módulo; são contadores atômicos, sem trava nova (a ordem de travas não muda), e servem para provar que a desmontagem e o `modunload` não deixam nada. `mount_vibefs` nativo monta um disco, uma imagem por `vnd(4)` ou vários discos (`mount(2)`, `-o ro`, `umount`). Uma imagem com GPT ganha um wedge `dk` do `vnd`: monta-se o disco inteiro (`vnd0d`); montar também o wedge ao mesmo tempo não é impedido pelo driver (limite registrado). `MNT_UPDATE` troca o modo nos dois sentidos, no módulo como no rump.
- **Um sistema de arquivos por disco, sem corrida.** O teste "este disco já está montado?" (`spec_node_getmountedfs`) e a marca de que o disco foi tomado (`spec_node_setmountedfs`) são um passo só, sob um mutex folha (`nbdev_lock`, criado no `INIT` do módulo e destruído no `FINI`): `vibefs_nbdev_open` marca o disco com o `mount` em andamento assim que passa no teste, e `vibefs_nbdev_close` desfaz a marca. Duas montagens simultâneas do mesmo disco, ou o mesmo disco repetido na lista de uma montagem, só deixam uma passar (a outra recebe `EBUSY`); uma montagem que falha em qualquer ponto solta os discos pelo mesmo caminho e a marca some. O mutex é folha: fica preso só em volta dessas duas chamadas e nunca espera por outra trava, então vem depois de todas as outras. O teste que vem antes (sem a trava) só poupa trabalho.
- **Operações de criação sem meia-aplicação.** `create`, `mkdir`, `mknod` e `symlink` criam o nome e o inode no núcleo e só depois pedem o vnode ao `vcache`. Se o vnode não puder ser feito (`ENOMEM`, ou `EIO` do `loadvnode`), a operação devolve o erro e desfaz a criação (`unlink` ou `rmdir` do nome recém-feito, como superusuário, ainda sob a trava de nomes e com o diretório travado pelo VFS), para que o chamador, que foi avisado da falha, não encontre o nome no diretório nem receba `EEXIST` numa nova tentativa. Se o desfazer também falha (diretório só-acréscimo, erro de E/S), o nome fica e o módulo imprime uma mensagem.
- **Pilha do kernel.** A pilha tem 16 KiB no amd64 e é de tudo o que está em cima e embaixo do sistema de arquivos. Regras: nenhuma função do módulo passa de 2048 bytes de quadro (`-Wstack-usage=2048` com `-Werror` no Makefile do módulo) e a cadeia estática mais funda que o grafo de chamadas do gcc mostra (`-fcallgraph-info=su`, `tests/netbsd/stackdepth.awk`, `tests/netbsd/check_kmod_stack.sh`, `make test-kmod`) não passa de 4608 bytes (medido: cerca de 4,8 KB antes do último ajuste de `em_to_tree`, que passou os 1,2 KB de cópias para o heap). Chamadas por ponteiro (a E/S do disco) não aparecem no grafo; a margem para elas e para o VFS é o resto dos 16 KiB, e não foi medida em execução (o `GENERIC` não tem `KSTACK_CHECK`). Para chegar lá, os buffers grandes foram para o heap (`vibefs_dir_root`, a leitura do cabeçalho da região, `em_to_tree`) e a busca na árvore ganhou variantes com tamanho máximo do registro (`vibefs_bt_lookup_iroot_cap`, `vibefs_bt_find_cap`), que devolvem `EBADMSG` se o registro é maior, para ler direto num extent sem um buffer de 2000 bytes. O limite é testado de verdade (`test_long_record` em `tests/test_inode.c`): uma árvore de extents com um registro 40 bytes maior que um extent, atrás de checksums bons, tem de dar `EBADMSG` em `vibefs_fs_bmap` e na leitura do arquivo (sob o ASan, copiar o registro inteiro estoura a pilha e o teste cai).
- **`getpages` e `gop_write` no módulo.** A falha de página com `PGO_LOCKED` usa `uvn_findpages` com `UFP_NOWAIT|UFP_NOALLOC|UFP_NOBUSY` e devolve `EBUSY` se não achou a página do centro: sem `UFP_NOBUSY` a página ficava ocupada para sempre e o `ioflush` segurava o `fstrans` do ponto de montagem, travando o `umount` (bug achado na primeira rodada na VM). Páginas lidas só viram sujas numa falha de escrita, e só `PG_FAKE` sai das lidas: `mmap` só de leitura não regrava nem muda `mtime`. A `gop_write` chamada pelo `pagedaemon` não escreve: devolve `ENOMEM` pelo `uvm_aio_aiodone_pages` e as páginas continuam sujas, para o `syncer`, `fsync` ou a desmontagem; o núcleo aloca com espera e faz E/S síncrona, o que o `pagedaemon` não pode.
- **O que fica de fora.** O canal de controle do `vibefsctl` (ioctl no ponto de montagem) no NetBSD: não é trivial, pede o protocolo por ioctl e um laço de entrega; segue pelo socket só no Linux. Não há kernel com `DIAGNOSTIC` ou `LOCKDEBUG` na máquina de desenvolvimento (`GENERIC` os tem comentados), então os testes do módulo rodam sem essas conferências. A bateria ATF `tests/fs/vfs` é do rump e não roda contra o kernel; no lugar, `test_rump_vibefs.sh` com `VIBEFS_NATIVE=mount_vibefs` roda a mesma bateria de operações sobre `vnd`. Uma corrida aberta: truncar ao mesmo tempo que uma `getpages` sem trava (o lock de nó do `genfs` não é usado; a `gop_write` limita ao tamanho do núcleo). `VOP_FDISCARD`, quando o núcleo tiver `PUNCH_HOLE`; UBC com `VOP_BMAP`.

### Ferramentas

| Ferramenta | Função |
| --- | --- |
| `newfs_vibefs` | Criar o sistema de arquivos |
| `mount_vibefs` | Montar, com a varredura do R25 (Linux: daemon FUSE, `make fuse`; NetBSD: `mount(2)` do módulo do kernel, em `os/netbsd/mount_vibefs/`; com o módulo carregado, `modload vibefs`) |
| `rump_vibefs` | NetBSD: o mesmo núcleo em espaço de usuário por p2k/puffs, para imagens em arquivo ou discos, com vários discos (`os/netbsd/rump_vibefs/`) |
| `vibefsctl` | Fase 1 (`tools/ctl/`): `scan`, `grow` (disco novo e disco que cresceu, montado ou não), `recreate`, `help`. Código de saída 0 ok, 1 falhou ou recusado, 2 uso; `-p` em todos dá saída para script. Fase 2: `freeze`, `thaw` (e `thaw --force`), `trim`. Fase 2 e depois: remover e diminuir disco, adicionar disco a um cluster, subvolumes, cluster e nós, freeze e thaw no cluster |
| `vibefsdebug` | Inspecionar o formato e conferir o sistema de arquivos inteiro, sem gravar nada (só `critical -r` grava, e só as cópias dos metadados críticos) |
| `fsck_vibefs` | Fase 2 (`tools/fsck/`): `fsck_vibefs [-n] [-S setor] disco...`, com o sistema desmontado. Aplica a transação pendente do journal; reescreve o mapa de bits e os contadores de uma região quando o resto lê sem problema (blocos marcados e sem dono são devolvidos; blocos em uso e marcados livres são marcados); monta uma vez com `FORCE` e `RECOUNT` (segunda cópia dos metadados críticos, lista de órfãos, resumo de livres, rótulos limpos), e nessa montagem corrige a contagem de links e põe o que está em uso e sem nome em `/lost+found` do subvolume (`#inode`). Confere de novo no fim. `-n` só confere. Saída 0 nada errado, 3 consertado, 1 sobraram problemas, 2 erro de uso ou E/S. O que ele não conserta (nó de árvore com checksum ruim, extents que se cruzam, entrada de diretório para inode livre, diretório sem caminho) é dito e fica |
| vibefsd | Daemon de gerência do cluster (fase 3): membros, quórum, eleição do mestre, cercamento |

O `vibefsdebug` segue estas regras:

- **Um comando por execução**, sem modo interativo: `vibefsdebug [-S setor] imagem... [comando [args]]`. Comandos: `summary` (padrão), `gpt`, `label [-b]`, `regions`, `region N`, `inode INO`, `block END [-x]`, `igroups N`, `subvols`, `devices`, `heartbeat`, `dir INO`, `check` e `critical [-r]` (as duas cópias de cada metadado crítico da região 0 e o estado de cada uma; com `-r`, regrava a que perdeu, com o sistema de arquivos desmontado).
- **Só leitura**: abre as imagens sem permissão de escrita, exceto em `critical -r`, o único comando que grava, e só as cópias dos metadados críticos.
- **A lógica fica no núcleo**: leitura do sistema de arquivos montado a partir dos discos (`vibefs_fsread`), percurso e conferência de árvores B+ (`vibefs_btree`) e conferência completa (`vibefs_check`). A ferramenta só formata a saída. Assim o `fsck_vibefs` e o driver reaproveitam o mesmo código.
- **Discos em qualquer ordem**, reconhecidos pelo `dev_uuid` do rótulo. `gpt` e `label` aceitam qualquer disco sozinho. Os demais comandos exigem todos os discos e, se faltar algum, dizem o índice e o UUID de cada um que falta.
- **Saída em texto estável**, uma linha `campo: valor` por informação. Listas têm uma linha por item, com pares `chave=valor`. Não há saída JSON por enquanto.
- **Código de saída**: 0 sucesso; 1 o `check` achou problemas, inclusive quando o mapa de regiões ou a geometria impedem abrir o sistema de arquivos; 2 erro de uso, erro de E/S ou nenhum rótulo legível.

O `check` confere, nesta ordem:

1. Discos: os dois GPTs, os dois rótulos e a lista de membros.
2. Regiões: mapa, cabeçalhos e mapas de bits.
3. Grupos de inodes: quais inodes estão em uso.
4. Arquivos de sistema e as árvores de subvolumes e de órfãos.
5. Cópia dos metadados críticos da região 0: onde está, se cabe numa região e não pisa em outra estrutura, as regras de posição do R31 e cada bloco crítico nas duas cópias (cópia ruim, cópias válidas que divergem, bloco ruim nas duas).
6. Diretórios, a partir da raiz de cada subvolume: formato do inode e das entradas, chaves em ordem crescente e dentro de cada nó, nomes sem `/` nem NUL, o hash de cada nome contra a chave, dois nomes iguais no mesmo hash, tipo da entrada contra o modo do inode, `i_parent` e `nlink` de cada diretório (2 mais o número de subdiretórios), subvolume do inode igual ao do diretório, `i_size` 0 e `i_blocks` igual ao número de nós da árvore.
7. Totais: contagens de links, inodes sem nome e o mapa de bits de cada região contra os blocos que as estruturas usam (a faixa da cópia conta como usada).

Cada problema sai numa linha `problem:`, com endereços no formato `região:bloco` e inodes no formato `região:bloco.slot`. Os campos reservados são conferidos como zero.

### Testes

- Testes unitários do núcleo contra arquivos de imagem, em qualquer máquina.
- Testes de modelo da camada de operações (`tests/test_model.c`): um oráculo POSIX em memória (nomes, tipos, donos, modos, flags, contagens de links, dados, arquivos apagados e ainda abertos) recebe as mesmas operações aleatórias que a camada, com quatro credenciais, e resultado e erro têm de ser iguais a cada passo; várias sementes, com desmontagem e montagem no meio e `vibefs_check` depois de cada montagem e no fim; injeção de falha de escrita (estado só leitura, `EROFS`, e o que foi confirmado está no disco depois da remontagem), disco cheio (`ENOSPC` sem estrago, e o espaço volta) e threads sobre nomes e dados. Os testes rodam com ASan e UBSan no alvo de sanitizers.
- Tabela de nós do FUSE (`tests/test_fnode.c`, em `make test`, sem libfuse): ids e contagens, links, adoção do `..` da raiz, `forget`, arquivo apagado que vive até o último `forget` (espaço liberado conferido), destruir com nós retidos (`EBUSY`), gancho de exportação e várias threads sobre `adopt`, `get` e `forget`.
- Núcleo do `vibefsctl` (`tests/test_ctl.c`, em `make test`): `scan` com duplicatas, disco faltando, cópia de snapshot e rótulos pendentes; `grow` com um e vários discos, blocos de 4 e 64 KiB, com e sem multihost, e as recusas; teto do mapa de regiões; LUN ampliada (quatro casos); um thread criando arquivos durante o grow, com `vibefs_check` depois; parada em toda escrita de um grow (disco novo em 4k e 64k, LUN), com `vibefs_check`, montagem e repetição do comando depois de cada uma (a única sobra aceita é a faixa antiga sem dono, que o check nomeia); `recreate` (cada recusa da classificação dos rótulos, retomada de um recreate interrompido com o mesmo nome e com outro, com a cópia de reserva do GPT adulterada, com cópia suja e `-f`, e disco sem GPT), e montagem simultânea de original e cópia, congelado, e parada em toda escrita do recreate; a ordem dos flush do recreate e do passo 3 do grow, lida do rastro de eventos da imagem; grow com a montagem viva e uma falha em cada escrita (disco novo e LUN, erro passageiro e permanente), grow recusado depois de uma falha de execução, e uma falha de alocação de memória em cada alocação do grow; o canal de controle (socket) em processo, com grow durante escrita, requisições malformadas, recusas e socket que sobrou, limites de discos por comando e no total (compilado com `VIBEFS_CTL_MAXDEVS=4`), e o acesso (modo, dono e tipo do diretório do socket e o dono do cliente; essa parte só roda como root e diz `skipped` quando não é). A parada usa `ti_budget` (a imagem de teste falha com `EIO` depois de N escritas, sem escrita pela metade).
- A linha de comando do `vibefsctl` (`tests/test_vibefsctl.sh`, em `make test`): uso, `scan` (inclusive `-p`, duplicata, disco faltando, e cada palavra e cada aviso de `scan` para rótulo copiado, congelado, congelado de modo misto, gerações diferentes, recreate pendente, rótulo danificado e disco sujo, com um daemon de imagem, `tests/ctl_helper`), `recreate` (inclusive `-f` com discos sujos), `grow` montado contra esse daemon (plano, recusas, `-U` e alvo com `-s`, só leitura) e o limite de discos por comando, `grow` desmontado e suas recusas) (que não gravam nada nas imagens), disco não em branco com e sem `-f`, disco que cresceu, e a verificação com `vibefsdebug check` depois de cada operação que grava.
- Operações do driver FUSE chamadas direto (`tests/test_fusedrv.c`, só em `make test-fuse`): as funções do libfuse que leem e respondem a requisição são trocadas por outras que registram a resposta, e o teste cobre o que o kernel real não faz ou não faz sem ser root. Isso inclui as respostas de cada operação (tipos, modos, números de dispositivo, donos, tempos, timeouts, flags de abertura, tipos do `readdir`, `statfs`, `access`), as contagens de `lookup`, qualquer uid e lista de grupos (inclusive mais de 64), `create` sobre nome que existe (com `O_TRUNC`, `EISDIR`), resposta que o kernel não aceita, `ENOMEM` em cada ponto de alocação de cada operação que muda algo (erro só se nada mudou, e nada retido), erro de `fsync` e `fsyncdir`, disco cheio (escrita curta, depois `ENOSPC`), leitura que falha no meio e referências devolvidas (a desmontagem recusa com `EBUSY` se sobrou uma).
- Integração do FUSE, separada de `make test` (a VM do NetBSD roda só `make test`): `make test-fuse` roda `tests/test_fuse.sh` nos builds normal e com sanitizers; a parte que só o superusuário pode fazer diz `SKIPPED` e é contada na linha final quando o script não roda como root. O script monta imagens de verdade, de um disco e de três, e usa `cp`, `ls`, `mkdir`, `rm`, `mv`, `ln`, `truncate`, `dd`, `find`, `stat`, `diff`/`cmp`, `fallocate` e `sha256sum`; arquivos esparsos com o mapa de `SEEK_DATA` e `SEEK_HOLE`, renomeações em lote, árvore de 3000 níveis, diretório de 2000 entradas, `readdir` com remoção no meio, arquivo grande com `fsync`, `O_APPEND` de quatro threads, `O_DIRECT`, arquivo usado depois do `unlink`, FIFO, socket, dispositivos e links simbólicos de todos os tamanhos, tempos, `RENAME_NOREPLACE` e `EXCHANGE`, permissões como outros usuários (quando o script roda como root), `fsx_vibefs` (aleatório contra um modelo, com `mmap`, `fallocate`, `truncate` e `O_DIRECT`) e `stress_vibefs stress` (threads sobre nomes, dados e diretórios, cada uma com um modelo). Depois desmonta (`fusermount3 -u` e os sinais `SIGTERM`, `SIGINT` e `SIGHUP`, inclusive com o ponto ocupado), roda `vibefsdebug check` (nenhum problema), remonta e confere que os dados continuam. Também faz o `vibefsctl grow` com o sistema montado e `stress_vibefs` escrevendo ao mesmo tempo (disco novo, depois disco que cresceu por `truncate`, depois outro novo), confere dados e espaço, desmonta, roda `vibefsdebug check`, remonta com os discos em outra ordem e confere de novo; com `-o noctl` o grow montado é recusado. Também testa as opções, a montagem só leitura, a montagem degradada, as recusas e códigos de saída, e a falha de disco (R30) com `SIGUSR1`: escritas dão `EROFS`, leituras seguem, e o que foi gravado antes está inteiro. Se o `/dev/fuse` ou o `fusermount3` não servem, o script diz o que falta e sai sem rodar.
- No NetBSD, `src/tests/fs/vfs/` roda via rump uma bateria de testes genéricos contra todos os sistemas de arquivos cadastrados; o vibefs entra por `tests/netbsd/fstest_vibefs.c`, e `tests/netbsd/build_atf_vfs.sh` monta uma cópia da bateria num diretório de trabalho (sem tocar em `/usr/src`) com o vibefs em todos os testes, e `run_atf_vfs.sh` roda só os casos `vibefs_*`, um por vez. Na máquina de desenvolvimento (NetBSD 11.1): os 74 casos passam, os 8 `t_rwtoro` inclusive (a troca de modo, ver "Troca de modo de uma montagem"). A bateria é do rump: o framework monta por `rump_sys_mount` num kernel rump, então não há como apontá-la para o módulo do kernel; no kernel valem `test_kmod_vibefs.sh` (que roda o `test_rump_vibefs.sh` com `VIBEFS_NATIVE`, a troca de modo por `mount_vibefs -o update,ro` e `-o update,rw` e o stress) e os testes do núcleo.
- `tests/netbsd/test_rump_vibefs.sh` (NetBSD, como root; `make test-rump`): monta imagens com o `rump_vibefs` e usa as ferramentas do sistema: nomes, links, atributos e flags, `dd` de vários tamanhos comparado por `cmp`, sobrescrita e acréscimo contra uma referência, truncamento, arquivo esparso de 1 GB, execução de um script do sistema de arquivos, fifo usado de verdade e nós de dispositivo com `rdev` conferido (maior e menor diferentes, bloco e caracter, também depois de remontar), diretório de 600 nomes com remoção parcial, `rename` (sobre nome existente, diretório entre pais com `nlink` e `..`, para dentro de si mesmo, sobre diretório cheio, dois nomes do mesmo arquivo, `link` e `unlink` de diretório, nomes movidos de um lado a outro com consultas no meio), tempos (`ctime` do `chmod`, truncar ao mesmo tamanho), flags (só-acréscimo com o arquivo de escrita aberto antes e depois, imutável), grupos BSD e System V, `atime` estrito e `noatime`, processos em paralelo sobre nomes e sobre regiões de um arquivo, o `rump_helper.c` (mapa com escrita e `write(2)` sobre as mesmas páginas, dados sujos no mapa gravados pela desmontagem, `O_APPEND`, tamanhos e deslocamentos perto de 2^63, handles de arquivo com `ESTALE` depois de apagar, disco cheio), desmontagem, `vibefsdebug check` limpo, uma segunda sessão de leitura e escrita sobre a imagem usada (inclusive depois de apagar e escrever 12 MiB), remontagem só leitura com uma bateria de operações que têm de falhar (e os dados iguais depois), duas imagens (montar, gravar, conferir, montar degradado com uma bateria igual, recusar sem o primeiro disco e sem a opção, com a mensagem), e montagens que têm de falhar (zeros, imagem cortada, arquivo que não existe, cache absurdo, discos de dois sistemas de arquivos) em laço, sem deixar nada na tabela de montagens. O que o script não alcança por ser montagem do puffs: o puffs tem a própria cache de páginas (então `getpages` e `gop_write` do driver nunca rodam no rump, só no módulo do kernel, 4b, que precisa do seu teste de `mmap` com escrita; pelo mesmo motivo o caso "mapa só de leitura não muda os tempos" (`mapro`) roda só no módulo: o puffs guarda os tempos do nó e, no `fsync`, devolve o `mtime` ao sistema de arquivos com `setattr`, que muda o `ctime`), não confere acesso por usuário (`t_unpriv`, do ATF, faz isso), não repassa `statvfs` (`df` mostra zeros em qualquer sistema de arquivos montado assim) nem `posix_fallocate`, e adia a escrita (um disco cheio dá `EIO` no lugar de `ENOSPC`, e a contagem exata é do `t_full`). Por isso `make test-rump` roda em seguida os casos ATF `vibefs_*` da bateria `tests/fs/vfs` do NetBSD (`build_atf_vfs.sh` e `run_atf_vfs.sh`, em `ATFDIR`, com os `t_rwtoro` como falha esperada por desenho: `VFSTEST_XFAIL`). Onde não pode rodar (sem root, fora do NetBSD, sem `/dev/puffs`) o script sai com 1 e diz o que falta; `VIBEFS_RUMP_SKIP_OK=1` o faz sair com 0 (um gate que não rodou não é aprovação). Não está em `make test` porque precisa do `rump_vibefs` feito pelo make do BSD (`os/netbsd/README.md`). Com `VIBEFS_NATIVE=<mount_vibefs>` o mesmo script roda sobre o módulo do kernel (cada imagem num `vnd`), e `tests/netbsd/test_kmod_vibefs.sh` (`make test-kmod`) faz o ciclo `modload`/`modunload` (quatro vezes, com o `sysctl` conferido), recusa de `modunload` montado, duas montagens do mesmo disco ao mesmo tempo (só uma vence, 8 vezes) e o mesmo disco duas vezes numa montagem, montagem só leitura, 25 montagens e desmontagens em laço, `fsx_vibefs` em paralelo e longo (`mmap` com e sem `msync`), `cp -R`, `diff -r`, `tar` e `mv`/`rm` em paralelo, coerência entre mapa e `write`, `vibefsdebug check`, remontagem com os dados iguais e a conferência de que os contadores voltam a zero. `check_kmod_stack.sh` confere a pilha.

## Paralelismo (fase 3)

### Modelo

Todos os servidores enxergam todos os discos (SAN, iSCSI ou NVMe-oF) e se coordenam pela rede. Não há servidor de dados no meio: cada nó lê e grava direto nos discos. A fase 3 tem dois degraus.

| Degrau | Como funciona |
| --- | --- |
| **3a: mestre de metadados** | Um nó eleito faz todas as alterações de metadados. Os outros pedem essas operações por RPC, mas leem e gravam dados direto no disco, com mapas de extents emprestados pelo mestre por prazo. Se o mestre cai, outro assume e repassa o log dele |
| **3b: simétrico** | Todo nó altera metadados, coordenado por tokens distribuídos, como no GPFS. Só será feito se o mestre virar gargalo |

### Membros, quórum e batimento

- **Tabela de nós** dentro do sistema de arquivos: UUID, nome, endereços e slot de cada nó. Endereços podem ser sobrepostos na máquina.
- **Área de batimento:** arquivo de sistema reservado desde o `newfs`, um bloco de 4 KiB por slot, 64 slots por padrão, pode crescer. O slot de 4 KiB, e não de um setor, garante que cada nó grave num setor só dele mesmo em discos 4Kn, sem ler e regravar o slot do vizinho. Cada nó grava ali um contador a cada segundo; os outros sabem quem está vivo mesmo com a rede partida.
- **Quórum:** maioria dos nós, com o disco desempatando. Permite clusters de 2 nós.

### Cercamento (fencing)

Antes de repassar o log de um nó morto, é preciso garantir que ele não grava mais nada.

- **Com reservas SCSI-3 PR ou NVMe:** os sobreviventes retiram a chave do nó morto, e o storage recusa as escritas dele.
- **Sem reservas:** autocercamento por prazo. O nó que não renova o batimento para toda a E/S e, se preciso, reinicia por watchdog.

### Empréstimos de extents (3a)

O cliente recebe do mestre o mapa de extents de um trecho de arquivo, com prazo e direito de leitura ou escrita. Para gravar além do alocado, pede alocação ao mestre. Quando o arquivo muda, o mestre revoga o empréstimo, e o cliente descarta o cache daquele trecho (`uvm` no NetBSD, `notify_inval_inode` no FUSE).

Com o arquivo pré-alocado, o mestre pode emprestar o mesmo trecho para escrita a vários nós ao mesmo tempo: o CIO passa a funcionar entre servidores, não só entre threads. No 3b, os tokens por faixa de bytes fazem o mesmo papel.

### Recuperação

O novo mestre, depois de cercar o antigo, repassa o log dele pela regra de versão, processa os órfãos, retoma operações longas e reemite os empréstimos.

### Daemon de cluster

A gerência do cluster (membros, quórum, eleição, cercamento) roda no daemon `vibefsd`, em espaço de usuário. O caminho de dados, os empréstimos e o batimento ficam no kernel. Detalhes em "Integração com sistemas operacionais".

### 3b, para não fechar portas

- Tokens de leitura e escrita em inodes, folhas de diretório e regiões; tokens por faixa de bytes nos dados.
- Gerência de tokens espalhada entre os nós, por hash do objeto.
- Antes de soltar um token, o nó força o log e grava o bloco.
- Metanode: um nó fica com a autoridade de um arquivo gravado por muitos ao mesmo tempo.
- Cada nó tem seu log e possui regiões para alocar sem conversar com ninguém.

### Evolução de um nó para vários

1. **Hoje:** uma máquina, flag `CLUSTER` desligada, um log, tabela de nós com uma entrada, área de batimento reservada.
2. **Storage compartilhado:** se os discos forem locais, acrescentam-se as LUNs do SAN e removem-se os discos locais com tudo montado (R01, R07).
3. **Ligar o cluster:** `vibefsctl cluster enable` liga a flag, registra a máquina como nó 1 e define o quórum. Pede uma remontagem rápida.
4. **Acrescentar nós, montado:** `vibefsctl node add` reserva o slot e cria o log; a máquina nova monta e entra.
5. **Para trás:** remover nós e voltar ao modo de nó único também funciona.

### Reservado no formato desde a fase 1

- Versão por bloco e por inode.
- Tabela de logs por slot.
- Resumo de espaço livre fora do journal.
- Tabela de nós e área de batimento.
- Campo "dono" no cabeçalho da região.
- Flag `CLUSTER`.

## Snapshots

### Snapshots externos (fase 2)

O sistema de arquivos sabe congelar: bloqueia o que modifica (a leitura continua), esvazia o journal e grava tudo no disco. Com o disco consistente, o storage, o LVM ou o `fss(4)` do NetBSD tiram o snapshot, e o sistema é descongelado. Comandos `vibefsctl freeze` e `vibefsctl thaw`; o `fss` usa a suspensão do VFS. No cluster (fase 3), o congelamento é coordenado entre os nós. Nada muda no formato.

**Fluxo:** `vibefsctl freeze`, snapshot no storage, `vibefsctl thaw`.

**Grupo de consistência:** com congelamento, snapshots tirados um disco por vez durante o congelamento já ficam coerentes, mas o grupo de consistência é recomendado (congelamento mais curto, todos os discos no mesmo instante). Sem congelamento, o grupo de consistência é obrigatório: a cópia fica em estado de queda súbita, e o journal resolve na montagem.

**Como está feito** (`vibefs_mount_ext_freeze` e `_thaw`): um `sync` com as operações andando; todas as operações são seguradas; mais dois `sync` (o segundo grava os mapas do que o primeiro liberou); a marca vai para os rótulos; e só o que modifica continua segurado (criar, gravar, apagar, renomear, mudar atributos, fechar pela última vez um arquivo apagado). Leitura, listagem e `sync` continuam, e o horário de acesso não é atualizado. `grow`, `remove`, `remount`, `trim` e criar ou apagar subvolume respondem `EBUSY`. Uma thread própria descongela no `thaw` ou quando o prazo vence (60 s; `-t` até 600 s); a desmontagem de um sistema congelado responde "ocupado" (`umount -f` descongela e desmonta). Se a marca não puder ser apagada no descongelamento, o sistema fica só para leitura. No módulo NetBSD, o `freeze` faz antes um `VFS_SYNC`, para levar ao disco o que foi alterado por `mmap`; e o `thaw` acha a montagem pela tabela de montagens, sem consultar o caminho, porque uma criação parada pode estar segurando a trava do diretório. No NetBSD, uma operação parada segura as travas dos vnodes em que trabalha: as buscas naquele diretório (ou a leitura daquele arquivo) esperam o `thaw`; o resto do sistema de arquivos segue. Reciclar um vnode com páginas alteradas por `mmap` durante o congelamento também espera, até o `thaw` ou o prazo. A suspensão do VFS do NetBSD (usada pelo `fss`) ainda não está ligada ao congelamento.

**Marca de congelamento**

- No congelamento, depois de esvaziar o journal, o sistema grava em todos os rótulos de todos os discos um identificador de congelamento aleatório de 64 bits, data e hora, UUID da máquina e um texto opcional (`vibefsctl freeze -l "backup diário"`), faz flush e só então responde "congelado". O descongelamento apaga a marca. No cluster, o coordenador grava a marca depois que todos os nós pararam.
- O conjunto sem marca é o original; o conjunto com marca é uma cópia de snapshot. O `vibefsctl scan` mostra, por exemplo: "vendas: cópia de snapshot, congelada em 06/12/2026 14:03, 'backup diário'".
- Todos os discos de uma cópia precisam ter o mesmo identificador de congelamento. Disco com outro identificador ou sem marca indica LUNs de snapshots diferentes ou cópia incompleta, e a montagem é recusada.
- A marca garante journal vazio: a cópia monta sem replay, e pode ser montada só leitura direto numa máquina onde o original não está visível.
- O congelamento tem prazo máximo (por exemplo, 60 segundos), com descongelamento automático.
- Se o original cair durante o congelamento, volta com a marca. A montagem de um conjunto marcado é recusada com mensagem clara: cópia → `vibefsctl recreate`; original depois de queda durante o congelamento → `vibefsctl thaw --force`, que apaga a marca.
- Snapshot sem congelamento não tem marca: a cópia é idêntica ao original. O `scan` avisa da duplicata (mesmo `fs_uuid` em dois conjuntos), a montagem por nome é recusada e só se monta com a lista explícita de discos.

**`vibefsctl recreate`** (como o `recreatevg` do AIX)

`vibefsctl recreate -n vendas_copia /dev/sdx /dev/sdy /dev/sdz`

1. Confere que os discos formam um conjunto completo e coerente. Se o journal não estiver vazio, faz o replay em espaço de usuário com o próprio núcleo.
2. Gera `fs_uuid` novo, `dev_uuid` novo para cada disco e o nome novo.
3. Regrava a identidade nos rótulos primário e de reserva (com a lista de membros), na tabela de dispositivos e no GPT (GUID do disco, GUID da partição, nome `vibefs:vendas_copia`). Os metadados não são tocados, porque carregam o `meta_uuid`, que não muda; a operação leva segundos.
4. Apaga a marca de congelamento e o "montado por", e grava no superbloco a origem da cópia.
5. Com `--single-node`, desliga a flag `CLUSTER` e esvazia a tabela de nós, para montar a cópia de um cluster numa máquina só.
6. Pode ser repetido se cair no meio: o primeiro passo grava em todos os rótulos a identidade nova pretendida.

**Na fase 1** (`vibefs_recreate`, `core/vibefs_ctl.c`): `-n` dá o nome (sem ele, o do original); `-N` só mostra o plano; `-f` deixa passar rótulos sujos (o conjunto é uma cópia consistente de queda, e a montagem fará a recuperação). O conjunto tem de estar completo, todo desmontado, e só ele. Ordem de gravação, cada etapa com flush: (1) a identidade pretendida (`sb_pending_fs_uuid`, `sb_pending_name`, `sb_pending_dev_uuid`) em todos os rótulos, primário em todos e depois reserva; (2) as duas cópias da tabela de dispositivos; (3) as identidades do GPT (GUID do disco, da partição, nome), cópia de reserva antes da primária; (4) os rótulos finais, sem a marca pendente e com a origem da cópia. Os rótulos sozinhos dizem até onde foi, então repetir o comando termina o que ficou (inclusive com uns discos já no estado final e outros ainda no pendente); o conjunto, num estado intermediário, aparece no `scan` como recreate pendente e a montagem é recusada. Como o `meta_uuid` não muda, nenhum metadado é regravado, e o original e a cópia montam juntos na mesma máquina. `--single-node` fica para a fase 3, com o cluster.

A cópia ganha um identificador de sistema de arquivos NFS diferente; identificadores de arquivo do original nunca abrem arquivos da cópia.

### Snapshots nativos (adiados, com formato reservado)

Somente leitura, em cadeia linear por subvolume. Método: redirect-on-write nos dados, cópia dos metadados e lista de mortos para liberar blocos sem contador de referências. Foi escolhido por ser o mais simples de implementar: reaproveita a alocação na escrita e o modo ordenado, e deixa a parte difícil (remoção) isolada em segundo plano.

- **Tirar um snapshot** só cria uma época nova; nada é copiado.
- **Escrita num trecho nascido antes do último snapshot:** aloca blocos novos, grava ali e aponta o extent do arquivo vivo para eles numa transação. O bloco antigo fica para o snapshot. Com bloco de dados grande, o bloco de dados inteiro é redirecionado.
- **Escrita num trecho nascido depois do último snapshot:** no lugar, como sempre.
- **Metadados:** antes da primeira alteração de um inode ou de uma folha da árvore de extents depois do snapshot, a versão antiga é copiada para a área do snapshot.
- **Leitura do snapshot:** usa o inode e o mapa de extents guardados; só a busca do inode percorre a cadeia de snapshots, uma vez por arquivo.
- **Lista de mortos:** um bloco substituído entra na lista do snapshot mais recente, com sua época de nascimento. Cada bloco tem um único dono (sistema vivo ou lista de um snapshot), então o mapa de bits continua servindo.
- **Apagar um snapshot**, em qualquer posição da cadeia: percorre a lista de mortos dele; o que nasceu depois do snapshot anterior é liberado, o resto passa para a lista do snapshot seguinte. Só metadados, proporcional ao que mudou, em segundo plano e retomável depois de uma queda. Agrupar a lista por época de nascimento, como o ZFS, deixa a passagem de um grupo inteiro em uma operação.
- **Contrapartida:** arquivos vivos se fragmentam onde foram reescritos depois de snapshots. Mitigação futura: desfragmentação em segundo plano.
- **Cluster:** no 3a, o empréstimo de escrita de um trecho antigo vem marcado como "precisa redirecionar", e o cliente pede blocos novos ao mestre.

### Reservado no formato desde a fase 1

| Onde | Reserva |
| --- | --- |
| Extent | 24 bits de época de nascimento dentro do campo de flags |
| Inode | 8 bytes de época da última cópia |
| Superbloco | Época atual de snapshot |
| Tabela de subvolumes | Tipo de entrada "snapshot" e raiz da lista de mortos |

Tudo zerado significa "nascido antes de qualquer snapshot": um sistema de arquivos criado hoje pode ligar snapshots no futuro sem conversão.

Clones graváveis ficam fora do escopo.

## Plano de testes

Nenhum projeto cobre tudo sozinho; a validação combina suítes conhecidas com um simulador de queda próprio.

### Correção e POSIX

| Projeto | O que testa | Onde roda |
| --- | --- | --- |
| xfstests (fstests) | Milhares de testes; o grupo `generic/` vale para qualquer sistema de arquivos: semântica, `fallocate`, mmap, DIO e casos de borda | Linux, inclusive FUSE |
| pjdfstest | Cerca de 8 mil verificações de POSIX: permissões, `link`, `rename`, `open`, `chown` | NetBSD, Linux, FUSE |
| `tests/fs/vfs` do NetBSD | Testes genéricos via rump contra todos os sistemas de arquivos cadastrados | NetBSD |
| cthon04 (Connectathon) | Comportamento exportado por NFS (R16) | Qualquer |

### Integridade dos dados e paralelismo

| Projeto | O que faz |
| --- | --- |
| fsx | Sequências aleatórias de leitura, escrita, truncamento, mmap, `fallocate` e DIO, conferindo cada byte contra um modelo em memória |
| fsstress | Operações de metadados aleatórias com muitos processos ao mesmo tempo; acha corridas e deadlocks |
| stress-ng (classe `filesystem`) | Dezenas de padrões de estresse concorrente |
| LTP | Testes de chamadas de sistema e de sistemas de arquivos no Linux |

### Consistência depois de queda

- **Simulador de queda próprio**, na camada de SO do núcleo: registra escritas e flushes, gera todos os estados de disco possíveis numa queda (prefixos e reordenações permitidas entre flushes) e verifica cada um: montar, conferir checksums e comparar o conteúdo com o esperado. Funciona igual no Linux, no NetBSD e no rump, e testa diretamente o R09 e o journal.
- **dm-log-writes** com o xfstests, no Linux: grava cada escrita e flush do disco e remonta o sistema de arquivos em cada ponto de queda.
- **CrashMonkey/ACE** como fonte de cargas que costumam revelar bugs de consistência.

**Escritas fora de ordem (feito em 25/12/2026, `tests/test_reorder.c`).** Grava cada escrita e flush de uma carga e monta imagens como um disco com cache volátil poderia deixar: o que um flush cobriu está lá, e do resto qualquer subconjunto, às vezes com uma escrita pela metade. Cada imagem tem de montar, passar no check e ter exatamente o conteúdo do último `sync` ou do seguinte. Roda com um disco, dois discos e blocos de 16 KiB, no `make test`. Com o flush do commit retirado de propósito, o teste falha. Não cobre queda durante a própria recuperação, sobrescrita no lugar, buracos, links, atributos nem árvores de muitos nós. No NetBSD, com três sementes, todas as imagens montaram. O teste achou dois defeitos:

- **Truncar antes do commit (corrigido em 25/12/2026).** O `truncate` zerava o resto do último bloco no lugar antes de o tamanho novo estar no journal, e uma queda no meio mostrava o tamanho antigo com zeros depois do ponto de corte. Agora o bloco é copiado, com os zeros, para um bloco novo, que entra no mapa na mesma transação do tamanho; o antigo é liberado depois. Continua zerando no lugar, com a mesma exposição, quando não há como alocar o bloco (disco cheio) e sempre em montagem sem journal, onde nada garante que a cópia chegue ao disco antes do mapa que aponta para ela.
- **Espaço preso depois de queda.** Um bloco liberado sai do mapa de bits numa transação posterior à que o liberou. Uma queda entre as duas o deixa marcado como usado e sem dono, até o `fsck_vibefs`. Nada é perdido nem usado duas vezes. Fechar a janela exige mudar o alocador ou o formato do journal.

O teste falha se um arquivo mostrar zeros indevidos. O espaço preso ele só conta; quando for corrigido, a contagem tem de virar falha.

### Robustez contra disco corrompido (R08)

- **AFL++ ou libFuzzer** alimentando a montagem e o `vibefsdebug` com imagens corrompidas. Regra: recusar ou devolver erro, nunca travar nem corromper memória.
- **syzkaller**, que suporta NetBSD e Linux, contra o módulo do kernel.

### Desempenho

- **fio:** E/S sequencial, aleatória, DIO, CIO e profundidade de fila.
- **filebench e dbench:** cargas de servidor de arquivos.
- **mdtest e IOR:** metadados e E/S em paralelo a partir de vários nós, as mesmas referências usadas para GPFS e Lustre.

### Testes do formato na fase 1

O `make test` roda tudo, no build normal e no build com AddressSanitizer e UndefinedBehaviorSanitizer; o `make test-all` repete com gcc e clang, GNU make e BSD make:

- testes unitários do núcleo contra arquivos de imagem;
- `vibefsctl` (scan, grow, recreate) no núcleo, em processo com o canal de controle, e pela linha de comando; o grow montado contra um daemon FUSE de verdade fica em `make test-fuse`;
- `newfs_vibefs` e `vibefsdebug` pela linha de comando, com todos os comandos e códigos de saída;
- matriz de formatos: bloco de dados de 4 KiB, 64 KiB, 1 MiB e 16 MiB contra regiões de 256 MiB, 1 GiB e 64 GiB, com um disco de setor 512 e com três discos de tamanhos diferentes e setor 4096 (última região parcial, disco com uma só região, disco pequeno). Cada sistema de arquivos passa pelo `check` do `vibefsdebug` sem nenhum problema, com os discos em qualquer ordem, e o resumo, o mapa de regiões, os GPTs e os rótulos têm de bater entre si. Combinações com menos de 64 blocos de dados por região têm de ser recusadas;
- cópia dos metadados críticos da região 0 (R31): em imagens de uma região, de várias regiões num disco só e de dois e três discos, com bloco de dados de 4 e de 64 KiB, onde o `newfs` põe a cópia; cada bloco crítico e cada cópia danificados (byte trocado, zerado, ilegível), com leitura, `check`, montagem só leitura que não grava e montagem de gravação que repara; as duas cópias ruins; o bloco de inodes julgado inode por inode; versão maior vence e o original no empate; queda entre as duas gravações, gravação cortada e cópia rasgada em cada ponto, com o reparo que não toca na única cópia boa; a ordem de escritas e flushes entre discos; as cópias iguais depois de uma carga de verdade, com e sem queda; disco faltando (o da região 0, o da cópia, os dois); superbloco que aponta a cópia para lugar errado;
- danos dirigidos, cada um com o problema esperado, e dano aleatório com semente fixa: sempre achado quando o checksum fica errado e, com o checksum refeito, nunca trava.

O fuzzing com AFL++ ou libFuzzer fica para depois, fora do `make test`, que precisa ser determinístico e rodar em qualquer compilador.

### Validação por fase

| Fase | Validação |
| --- | --- |
| 1 | pjdfstest, fsx, fsstress (o `fsx_vibefs` e o `stress_vibefs` próprios já rodam em `make test-fuse`; o pjdfstest e o xfstests ainda não estão instalados), `generic/` do xfstests via FUSE, `tests/fs/vfs` via rump (74 de 74 na máquina de desenvolvimento, ver "Testes"; no módulo do kernel, o `test_kmod_vibefs.sh`), fuzzing do formato |
| 2 | Tudo da fase 1, mais o simulador de queda próprio, dm-log-writes e fio com CIO |
| 3 | fsstress e fsx em vários nós ao mesmo tempo, mdtest e IOR, queda do mestre e de clientes durante a carga, testes de cercamento |

## Fases e próximos passos

| Fase | Entrega | Critério para avançar |
| --- | --- | --- |
| 1 | Formato completo; núcleo; `newfs_vibefs` e `vibefsdebug` contra imagens; driver FUSE no Linux; depois módulo NetBSD, primeiro como `rump_vibefs` e depois no kernel. Nó único, sem journal, aumentar montado, vibefsctl recreate, só leitura na desconexão de disco, cópia dupla dos metadados críticos da região 0 | Bateria `tests/fs/vfs` passando via rump; imagens sobrevivem a testes de carga com desmontagem limpa |
| 2 | Journal; garantia do R09 depois de quedas; subvolumes; diminuir e remover disco; TRIM; congelamento (freeze/thaw) para snapshots externos | Testes de queda simulada (processo morto, escrita cortada) sempre recuperam um sistema de arquivos consistente |
| 2b | Relocação de arquivos (ver "Relocação de arquivos"), antes da fase 3 | Remover um disco com os dados espalhados por todas as regiões funciona com carga, e uma queda no meio se recupera |
| 3a | Cluster com mestre de metadados, empréstimos de extents, quórum, batimento e cercamento | Dois e três nós sob carga, com queda do mestre recuperada sem perda |
| 3b | Cluster simétrico com tokens distribuídos | Só se o mestre virar gargalo |

Na fase 1, uma queda sem journal pode deixar o sistema de arquivos inconsistente e sem `fsck` para consertar. É aceitável nessa etapa de desenvolvimento: recria-se a imagem.

### Estado da fase 1

**Concluída em 18/12/2026.** O que ficou sem rodar (`pjdfstest`, `xfstests`, `fsstress`, NFS com cliente real, máquina big-endian, diretórios de milhões de entradas) foi adiado por decisão do dono do projeto.

**Pronto.**

- Formato completo e núcleo portátil: rótulos e superbloco, regiões e alocador, inodes (inline, extents no inode, árvore de extents), diretórios, árvore B+, cache de metadados e thread de gravação, cópia dupla dos metadados críticos da região 0 (R31), vários discos e disco faltando, `MULTIHOST` com batimento, aumentar montado, `vibefsctl` (`scan`, `grow`, `recreate`, `info`), só leitura na falha de disco em execução (R30) e troca de modo de uma montagem entre leitura e escrita e só leitura (ver "Troca de modo de uma montagem").
- Ferramentas: `newfs_vibefs`, `vibefsdebug` (com `check`) e `vibefsctl`.
- Drivers: FUSE no Linux (`make fuse`, `make test-fuse`); no NetBSD, `rump_vibefs` e o módulo do kernel `vibefs.kmod` com `mount_vibefs`.
- Validação: `make test` (núcleo, ferramentas, modelo POSIX, queda simulada, sanitizers); `fsx_vibefs` e `stress_vibefs` próprios no FUSE e no módulo do kernel; bateria `tests/fs/vfs` do NetBSD via rump, 74 de 74; `test_kmod_vibefs.sh` no kernel (ciclos de `modload`, montagem de vários discos, troca de modo, stress, profundidade de pilha).
- Critério de saída da tabela de fases: "bateria `tests/fs/vfs` passando via rump" (cumprido, 74 de 74) e "imagens sobrevivem a testes de carga com desmontagem limpa" (cumprido: o `stress_vibefs`, o `fsx_vibefs` e o stress do módulo terminam com desmontagem limpa e `vibefs_check` sem problema).

**Fora da fase 1 (registrado, não feito).**

- Atributos estendidos e ACLs (R15), `RENAME_EXCHANGE`, `copy_file_range` próprio, `ioctl` e `chattr` (flags `FS_IOC_*`), travas feitas pelo daemon. Zerar e colapsar (`FALLOC_FL_ZERO_RANGE` e afins) não existem; furar buraco e TRIM estão feitos (ver "Camada de inodes").
- Journal e `fsck_vibefs` (R10): feitos na fase 2 (ver "Estado da fase 2"). Um sistema de arquivos da fase 1, sem journal, pode ficar incoerente numa queda; `fsck_vibefs` conserta o que está listado acima.
- Canal de controle do `vibefsctl` no NetBSD (ioctl no ponto de montagem) e varredura automática fora do Linux.
- Bateria do NetBSD contra o módulo do kernel: o framework é do rump; no kernel vale o `test_kmod_vibefs.sh`.
- `pjdfstest`, `generic/` do `xfstests` e `fsstress` ainda não foram rodados (não estão instalados nas máquinas de desenvolvimento).
- Cache de páginas no NetBSD: `read`, `write` e `mmap` pelo UBC, com gravação por trás (fase 2; a fase 1 gravava direto). O benchmark do Enlightenment 16 (`docs/benchmark-e16.md`) foi medido antes da gravação por trás.

**Limites conhecidos.**

- Troca de modo no FUSE: o kernel do Linux não avisa o daemon (ver "Troca de modo de uma montagem"); os rótulos ficam sujos até a desmontagem.
- Troca de modo no NetBSD sem `fstrans` nas operações de vnode: a exclusão de escritores vem de `nm_remounting` no `open` e de `vflush`, e a porta do núcleo detém o resto. Só um `write` já em curso quando a troca começa passa pela porta, que o espera.
- Um arquivo apagado e ainda aberto cujo último `close` vem com a montagem em só leitura fica como órfão no disco até a próxima montagem (ou troca) para leitura e escrita.
- Montar a imagem inteira e um wedge `dk` da mesma imagem ao mesmo tempo não é impedido pelo driver NetBSD.
- Os nós de dispositivo e fifo não têm o tempo atualizado com o uso.
- No NetBSD o módulo lê e grava o disco com buffers próprios, direto na estratégia do disco, sem passar pelo buffer cache do dispositivo de bloco. Quem abrir o mesmo dispositivo de bloco com o sistema montado (`dd`, `fsck`) pode ver cópias velhas no buffer cache; não é um uso suportado.

### Estado da fase 2

Em andamento. A ordem combinada: journal, `fsck_vibefs`, diminuir e remover disco montado (com o que falta do crescer), subvolumes; depois: TRIM e furar buraco (feitos), congelamento.

**Pronto.**

- Journal físico de refazer (R09, R30): ver "Como está implementado (fase 2)" e A.17; `newfs_vibefs -j`, `vibefsdebug journal [-r]`. Testado com cortes de escrita em cada ponto do commit, do checkpoint e do superbloco do journal, com imagem do log danificada, e com a suíte inteira rodando em imagens com journal (`VIBEFS_TEST_JOURNAL=1`).
- `fsck_vibefs` (R10), como descrito na tabela de ferramentas; `test_fsck` cobre contagem de links, arquivo sem nome, bitmap com vazamento e bloco livre marcado, transação pendente, `-n`.
- Remover disco montado (parte do R01): `vibefs_mount_remove`, `vibefsctl remove` (montado, pelo canal do daemon, e desmontado), freeze/thaw das operações para copiar uma região. Ver "Diminuir ou remover um disco (montado)". `test_shrink` cobre remover o disco 0 e o 1, com e sem journal, 2 e 3 discos, uma região por disco, recusa por falta de vaga (nada muda), plano `-N`; o disco que sai fica sem rótulo e sem GPT e o sistema segue montado e depois remonta só com os que ficam.
- Subvolumes (R24): criar, listar, apagar (em segundo plano, retomado na montagem), montar por nome ou número (FUSE). Ver "Subvolumes".
- Correção no driver FUSE: `readdirplus` não faz mais consultas dentro da travessia do diretório (entrava na porta de novo e travava contra o commit do journal).

### Fora do escopo

- Cópia-na-escrita de tudo, ao estilo btrfs ou ZFS; clones graváveis; compressão; criptografia.
- RAID interno e cópia dupla de metadados, exceto os metadados críticos da região 0 (R31). Proteção contra falha de disco fica com RAID por hardware ou storage externo; cópia dupla geral só será considerada se um dia houver réplicas.
- Compatibilidade com o formato do JFS.
- Compatibilidade de nomes com Windows (fica com o Samba).

### Adiados, com espaço já previsto

- Atributos estendidos e ACLs (R15).
- Sub-blocos para arquivos pequenos com bloco de dados grande.
- Tipo de região (só metadados ou só dados), permitindo metadados em SSD.
- Log em disco separado; registro de bytes alterados no journal.
- Bloco de metadados maior que 4 KiB.
- Cotas por subvolume.
- Vários subvolumes montados ao mesmo tempo na mesma máquina; junções de subvolumes.
- Snapshots nativos por redirect-on-write com lista de mortos (ver "Snapshots").

### Cotas (a especificar, não implementado)

Registrado em 24/12/2026. Ainda não há especificação de cotas, nem fase definida. O que já existe: o superbloco reserva um inode de cotas, o inode tem folga para cotas e projeto, e "Cotas por subvolume" está entre os adiados.

Pontos a decidir antes de implementar:

- **De quem.** Usuário, grupo, projeto (árvore de diretórios), subvolume; quais deles.
- **Do quê.** Blocos, inodes ou os dois.
- **Limites.** Só rígido, ou também flexível com prazo de tolerância.
- **Contagem.** Atualizada na mesma transação que aloca e libera, e refeita pelo `fsck`.
- **Cluster (fase 3).** Como os nós dividem o saldo sem consultar um único ponto a cada alocação.
- **Ferramentas.** Comandos do `vibefsctl` e as interfaces de cota do Linux e do NetBSD.

ACLs e atributos estendidos (R15) seguem reservados no formato e adiados, também sem fase definida.

### Remoção de discos dividida entre nós (fase 3, a especificar)

Registrado em 24/12/2026. Num cluster com dezenas de discos, pode-se querer retirar vários de uma vez, com cada nó esvaziando uma parte. O desenho da remoção não deve fechar essa porta: a unidade de trabalho é a região (ou o trecho de arquivo), e o estado gravado em disco é por região, sem marca global de "há uma remoção em andamento". Hoje há um só espelho em memória e uma remoção por vez; coordenar quem faz o quê fica para a fase 3.

### Setores defeituosos: arquivo fantasma (ideia registrada, não implementada)

Registrada em 24/12/2026. Ainda não tem fase definida.

**Hoje** não há mapa de setores defeituosos, e nenhum bloco ou região é marcado para não ser mais usado. Um erro de leitura chega a quem leu e nada é anotado. Um erro de gravação deixa a montagem só leitura (ver "Disco que sai (R30)"). Na remoção de disco, um setor ilegível faz a remoção parar, mesmo que esteja em espaço livre quando a região é copiada inteira.

**Ideia.** Um arquivo do sistema, sem nome, ocupa os blocos identificados como ruins. Para saber onde eles estão, basta ler o mapa de blocos dele.

- Usa o inode 1, hoje reservado e sem uso, e o mapa de blocos comum (extents ou árvore): nenhuma estrutura nova no disco.
- Os blocos ficam ocupados no mapa de bits, então o alocador não os usa. Nenhuma mudança no alocador.
- O conteúdo não é lido nem gravado. O arquivo não aparece em diretório algum; um comando do `vibefsctl` lista os blocos.
- Um erro ao ler ou gravar um arquivo já diz qual é o arquivo: o bloco sai dele e passa para o fantasma, sem precisar de mapa de bloco para arquivo.

**Pontos a resolver antes de implementar:**

- A unidade é o bloco de dados inteiro, não o setor.
- Estruturas em posições fixas (rótulos, cabeçalhos e mapas de bits de região, journal) não podem ser cobertas pelo arquivo.
- O endereço de bloco é lógico (região, bloco). Quando uma região muda de disco, os blocos ruins do lugar antigo têm de ser liberados. Uma região vazia com bloco ruim não pode receber outra região sem tratar esse bloco, ou os dados cairiam sobre o defeito.
- O que fazer com o conteúdo do bloco ruim: copiar o que for legível e informar o arquivo danificado.
- Na remoção de disco, não ler os blocos livres nem os do fantasma.
- O `vibefsck` e o `vibefsdebug check` têm de aceitar o inode 1 nesse papel.

### `fsck`: diretórios perdidos e pedaços soltos (ideias registradas, não implementadas)

Registradas em 24/12/2026. Ainda não têm fase definida.

**Hoje** o `fsck_vibefs` leva para `/lost+found` (um por subvolume, criado quando é preciso) o arquivo cujo inode está em uso e que nenhum diretório aponta, com o nome `#<número do inode>`. Um diretório em uso que não se alcança só é relatado, e blocos sem inode que os descreva não são aproveitados.

- **Religar diretórios perdidos.** Levar para `/lost+found` também o topo de cada árvore de diretórios que não se alcança, acertando a entrada `..` e os contadores de links, sem criar ciclos.
- **Recuperar pedaços.** Tentar montar arquivos a partir do que sobrou quando o inode ou os nós da árvore se perderam. Os blocos internos trazem no cabeçalho o número do dono (nós de árvore e de diretório) e têm checksum; os blocos de dados não têm cabeçalho, então um bloco de dados solto não diz de quem é. Precisa definir até onde vale a pena, e não pode devolver a um usuário conteúdo apagado de outro, nem confiar em um bloco forjado numa imagem maliciosa.

Falta também conferir o que o `fsck` faz hoje com um bloco de diretório ilegível.

### Lista de pendências pedidas (25/12/2026)

- **Teste:** comparar o desempenho com bloco de 16 KiB (`newfs_vibefs -b 16k`) com o FFS de 16K/2K (sem repetir o teste de 4K, que já existe), medindo o tempo e o espaço ocupado (o Vibe FS não tem fragmentos). **Feito em 25/12/2026** (`docs/benchmark-py16.md`).
- **Melhoria, no fim da fila:** remoção de disco em segundo plano, com comando de status (fase, copiado, falta, velocidade), cancelamento e opção de esperar; depois, retomada após um reinício.
- **Defeito achado pelo teste de queda (25/12/2026), a decidir:** espaço preso depois de queda (ver "Consistência depois de queda").

### Riscos e pontos a conferir

- **Vários discos no genfs:** confirmar no código do NetBSD 11 se o `VOP_BMAP` por trecho basta (plano A) ou se precisa de estratégia própria (plano B).
- **Ordem do `readdir` pelo hash:** `ls -l` em diretórios enormes lê inodes fora de ordem.
- **Autocercamento sem SCSI-3 PR** depende de tempo e é mais fraco; para cluster em produção, preferir storage com reservas.
- **Complexidade da fase 3b** muito maior que a das outras fases; por isso ela só entra se for necessária.
- **Crescer partição em uso no NetBSD 11:** conferir se um wedge GPT pode ser redimensionado com o sistema montado; se não puder, o crescimento de LUN no NetBSD pede uma remontagem rápida.
- **Montagem FUSE dentro do WSL2:** conferido, funciona (ver "Driver FUSE"). O teste de integração roda lá, em `make test-fuse`; se `/dev/fuse` ou `fusermount3` faltarem, o script avisa que não rodou e sai com 0.
- **Estado do `buildrump.sh`:** se formos rodar componentes rump no Linux, conferir se a ferramenta ainda compila com o NetBSD 11 e com os compiladores atuais. A alternativa é rodar o `rump_vibefs` e a bateria `tests/fs/vfs` só na VM NetBSD.

## Apêndice A: formato detalhado

Este apêndice fixa cada byte do formato 1. O `core/vibefs_format.h` o implementa campo a campo; quando os dois divergirem, vale este texto.

### A.1 Convenções

- **Inteiros:** little-endian. `u8`, `u16`, `u32`, `u64` sem sinal; `i64` com sinal, em complemento de dois.
- **UUIDs:** 16 bytes na ordem do texto (RFC 4122). Só no GPT são gravados na ordem mista do UEFI.
- **Datas:** `i64` segundos desde 1970 + `u32` nanossegundos (12 bytes). Onde a tabela diz "data (16)", seguem 4 bytes reservados.
- **Textos:** campos de tamanho fixo, completados com NUL; um texto que ocupa o campo inteiro não tem NUL final.
- **Endereço de bloco:** `região << 32 | bloco`, com o bloco de 4 KiB dentro da região.
- **Número de inode:** `região << 32 | bloco << 3 | posição`, com a posição do inode (0 a 7) dentro do bloco.
- **Zero significa "nenhum"** em endereços e números de inode: o bloco 0 da região 0 é sempre o cabeçalho da região, que nunca é apontado.
- **Posições físicas:** em blocos de 4 KiB, contadas do início da partição.
- **Reservado:** gravado com zero, conferido como zero pelo `vibefsdebug` e ignorado pelo driver.
- **Checksum:** `CRC32C(meta_uuid ‖ estrutura com o campo de checksum zerado)`, CRC32C padrão (Castagnoli, valor inicial e XOR final `0xFFFFFFFF`). Na prática, o estado do CRC depois dos 16 bytes do `meta_uuid` é calculado uma vez na montagem.

### A.2 Cabeçalho comum (64 bytes)

Começa todo bloco de metadados de 4 KiB, exceto os blocos de inodes.

| Offset | Campo | Tipo | Conteúdo |
| --- | --- | --- | --- |
| 0 | magic | 4 bytes | Ver "Magics" |
| 4 | checksum | u32 | Ver A.1 |
| 8 | endereço próprio | u64 | Endereço de bloco; nos rótulos, a posição física |
| 16 | versão | u64 | Sobe a cada alteração; nos rótulos, a geração do superbloco |
| 24 | `fs_id` | 16 bytes | O `meta_uuid` |
| 40 | dono | u64 | Inode dono da árvore ou do arquivo de sistema; para mapa de bits e árvore de grupos, o endereço do cabeçalho da região; 0 nos rótulos |
| 48 | tipo | u16 | Ver tabela abaixo; 0 onde não se aplica |
| 50 | nível | u16 | Nível do nó na árvore, 0 nas folhas; 0 nos demais blocos |
| 52 | específico | 12 bytes | Depende do magic (ver cada estrutura) |

| Tipo | Uso |
| --- | --- |
| 1 | Árvore de extents |
| 2 | Árvore de diretório |
| 3 | Árvore de grupos de inodes |
| 4 | Tabela de subvolumes |
| 5 | Lista de órfãos |
| 6 | Atributos estendidos (reservado) |
| 7 | Lista de mortos de snapshot (reservado) |
| 16 | Mapa de regiões |
| 17 | Resumo de espaço livre |
| 18 | Tabela de dispositivos |
| 19 | Tabela de logs |
| 20 | Tabela de nós |

### A.3 Rótulo (64 KiB)

| Bloco do rótulo | Conteúdo |
| --- | --- |
| 0 | Superbloco (A.4) |
| 1 a 15 | Lista de membros (A.5) |

O rótulo primário começa na posição física 16 (64 KiB); o de reserva, nos últimos 64 KiB da partição.

### A.4 Superbloco (4096 bytes, magic `VIBE`)

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | Cabeçalho comum | 64 |
| 64 | versão do formato (1) | u32 |
| 68 | reservado | u32 |
| 72 | `fs_uuid` | 16 |
| 88 | nome | 32 |
| 120 | data de criação | data (16) |
| 136 | log2 do bloco de metadados (12) | u8 |
| 137 | log2 do bloco de dados (12 a 24) | u8 |
| 138 | log2 da região (28 a 36) | u8 |
| 139 | log2 do inode (9) | u8 |
| 140 | reservado | u32 |
| 144 | `compat` | u64 |
| 152 | `ro_compat` | u64 |
| 160 | `incompat` | u64 |
| 168 | inode do mapa de regiões | u64 |
| 176 | inode do resumo de espaço livre | u64 |
| 184 | inode da tabela de dispositivos | u64 |
| 192 | inode da tabela de subvolumes | u64 |
| 200 | inode da lista de órfãos | u64 |
| 208 | inode da tabela de logs | u64 |
| 216 | inode da tabela de nós | u64 |
| 224 | inode da área de batimento | u64 |
| 232 | inode de cotas (reservado) | u64 |
| 240 | reservado | 16 |
| 256 | estado: 0 limpo, 1 sujo | u32 |
| 260 | número de discos | u32 |
| 264 | tamanho do mapa de regiões (maior número lógico + 1) | u32 |
| 268 | reservado | u32 |
| 272 | contador global de geração de inodes | u64 |
| 280 | semente do hash de diretórios | 16 |
| 296 | época atual de snapshot (reservada) | u64 |
| 304 | última montagem | data (16) |
| 320 | última gravação | data (16) |
| 336 | contagem de montagens | u32 |
| 340 | reservado | u32 |
| 344 | congelamento: identificador (0 = sem marca) | u64 |
| 352 | congelamento: data | data (16) |
| 368 | congelamento: UUID da máquina | 16 |
| 384 | congelamento: texto | 64 |
| 448 | origem da cópia: `fs_uuid` do original | 16 |
| 464 | origem da cópia: identificador de congelamento | u64 |
| 472 | origem da cópia: data do `recreate` | data (16) |
| 488 | `recreate` em andamento: `fs_uuid` pretendido | 16 |
| 504 | `recreate` em andamento: nome pretendido | 32 |
| 536 | cópia dos metadados críticos da região 0 (R31): disco | u32 |
| 540 | cópia: número de blocos de 4 KiB da faixa | u32 |
| 544 | cópia: posição física do primeiro bloco da faixa nesse disco | u64 |
| 552 | reservado | 472 |
| 1024 | **parte própria do disco:** `dev_uuid` | 16 |
| 1040 | índice do disco | u32 |
| 1044 | setor lógico, em bytes | u32 |
| 1048 | tamanho da partição, em blocos de 4 KiB | u64 |
| 1056 | disco da região 0 (índice) | u32 |
| 1060 | reservado | u32 |
| 1064 | posição física da região 0 | u64 |
| 1072 | última máquina que montou: UUID | 16 |
| 1088 | última máquina que montou: nome | 64 |
| 1152 | `recreate` em andamento: `dev_uuid` pretendido | 16 |
| 1168 | reservado | 2928 |

**Flags de recurso**

| Flag | Campo | Bit |
| --- | --- | --- |
| `LOG` | `incompat` | 0 |
| `RECOVER` | `incompat` | 1 |
| `CLUSTER` | `incompat` | 2 |
| `SUBVOL` | `ro_compat` | 0 |
| `XATTR` | `ro_compat` | 1 |
| `MULTIHOST` | `compat` | 0 |

Um driver recusa montar com bit desconhecido em `incompat`, monta só leitura com bit desconhecido em `ro_compat` e ignora bits desconhecidos em `compat`.

### A.5 Lista de membros (blocos 1 a 15 do rótulo, magic `VMEM`)

Específico do cabeçalho: índice da primeira entrada do bloco (u32, offset 52) e número de entradas no bloco (u16, offset 56). Entradas a partir do offset 64, 126 por bloco, 1.890 no total.

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | `dev_uuid` | 16 |
| 16 | índice | u32 |
| 20 | estado: 1 ativo, 2 saindo | u32 |
| 24 | tamanho da partição, em blocos de 4 KiB | u64 |

### A.6 Cabeçalho de região (bloco 0 da região, magic `VREG`)

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | Cabeçalho comum (endereço próprio = `região << 32`) | 64 |
| 64 | número lógico da região | u32 |
| 68 | tamanho, em blocos de 4 KiB | u32 |
| 72 | estado: 1 ativa, 2 esvaziando, 3 retirada | u8 |
| 73 | tipo (reservado): 0 misto | u8 |
| 74 | dono: slot do nó (reservado, fase 3) | u16 |
| 76 | número de blocos do mapa de bits | u32 |
| 80 | blocos livres (oficial) | u32 |
| 84 | inodes livres (oficial) | u32 |
| 88 | dica do maior trecho livre, em blocos de 4 KiB | u32 |
| 92 | reservado | u32 |
| 96 | raiz da árvore de grupos de inodes (endereço; 0 = vazia) | u64 |
| 104 | reservado | 3992 |

### A.7 Bloco do mapa de bits (magic `VBMP`)

Específico do cabeçalho: número do bloco da região coberto pelo primeiro bit (u32, offset 52). A partir do offset 64, 4032 bytes de bits: o bit `n` (do menos significativo para o mais significativo) do byte `k` corresponde ao bloco `primeiro + 8k + n`. 1 = ocupado. O cabeçalho da região e os blocos do próprio mapa ficam marcados como ocupados.

### A.8 Arquivos de sistema vetoriais (magic `VSYS`)

Mapa de regiões, resumo de espaço livre, tabela de dispositivos, tabela de logs e tabela de nós são inodes de sistema cujos blocos de dados são vetores de entradas de tamanho fixo. Específico do cabeçalho: índice da primeira entrada do bloco (u32, offset 52), tamanho da entrada (u16, offset 56) e entradas por bloco (u16, offset 58). Entradas a partir do offset 64; uma entrada nunca atravessa blocos.

Os blocos do mapa de regiões, e os nós de árvore de extents do seu inode, ficam sempre na região 0: é o que permite ler o mapa sem já ter o mapa. O mapa de regiões e a tabela de dispositivos têm todos os extents dentro do próprio inode (até 14) e na região 0, o que permite descrevê-los a partir do bloco de inodes de sistema e copiá-los (R31).

**Mapa de regiões** (32 bytes, 126 por bloco)

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | disco (índice) | u32 |
| 4 | tamanho, em blocos de 4 KiB | u32 |
| 8 | posição física | u64 |
| 16 | estado: 0 número nunca usado, 1 ativa, 2 esvaziando, 3 retirada | u8 |
| 17 | tipo (reservado): 0 misto | u8 |
| 18 | reservado | 6 |
| 24 | progresso do esvaziamento | u64 |

**Resumo de espaço livre** (16 bytes, 252 por bloco; não passa pelo journal)

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | blocos livres | u32 |
| 4 | inodes livres | u32 |
| 8 | maior trecho livre | u32 |
| 12 | flags: bit 0 = entrada válida | u32 |

**Tabela de dispositivos** (64 bytes, 63 por bloco)

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | `dev_uuid` | 16 |
| 16 | índice | u32 |
| 20 | estado: 1 ativo, 2 saindo, 3 removido | u8 |
| 21 | papel (reservado): 0 dados | u8 |
| 22 | reservado | u16 |
| 24 | tamanho da partição, em blocos de 4 KiB | u64 |
| 32 | setor lógico, em bytes | u32 |
| 36 | reservado | 28 |

**Tabela de logs** (64 bytes, 63 por bloco)

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | inode do log (0 = ainda sem log) | u64 |
| 8 | tamanho, em blocos de 4 KiB | u64 |
| 16 | posição do último checkpoint | u64 |
| 24 | sequência do último checkpoint | u64 |
| 32 | slot do nó | u16 |
| 34 | estado | u16 |
| 36 | reservado | 28 |

**Tabela de nós** (128 bytes, 31 por bloco)

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | UUID do nó | 16 |
| 16 | slot | u16 |
| 18 | estado | u16 |
| 20 | reservado | u32 |
| 24 | nome | 64 |
| 88 | endereço 1 (IPv6, ou IPv4 mapeado em IPv6) | 16 |
| 104 | endereço 2 | 16 |
| 120 | porta | u16 |
| 122 | reservado | 6 |

### A.9 Slot de batimento (4096 bytes, magic `VHBT`)

Não passa pelo journal; cada nó grava só o próprio slot.

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | Cabeçalho comum | 64 |
| 64 | contador | u64 |
| 72 | data da gravação | data (16) |
| 88 | UUID do nó | 16 |
| 104 | slot | u16 |
| 106 | estado | u16 |
| 108 | reservado | u32 |
| 112 | nome da máquina | 64 |
| 176 | reservado | 3920 |

### A.10 Inode (512 bytes, magic `VINO`)

O cabeçalho segue a tabela de "Inodes". Valores fixados:

- **Modo:** valores tradicionais do Unix, iguais no NetBSD e no Linux: `0010000` FIFO, `0020000` dispositivo de caractere, `0040000` diretório, `0060000` dispositivo de bloco, `0100000` arquivo, `0120000` link simbólico, `0140000` socket, mais as permissões em `07777`. Modo 0 = inode livre.
- **Flags (offset 36):** bit 0 nodump, 1 imutável, 2 só-acréscimo, 3 opaco (de usuário); bit 16 arquivado, 17 imutável, 18 só-acréscimo (de sistema). Os valores coincidem com os do NetBSD; no Linux, `FS_IMMUTABLE_FL`, `FS_APPEND_FL` e `FS_NODUMP_FL` correspondem aos bits 17, 18 e 0.
- **Flags internas (offset 52):** bit 0 `CIO`; bit 1 `SYSTEM`, presente em todo inode de sistema. Demais reservados. O driver nunca abre um inode `SYSTEM` por identificador NFS nem por nenhum caminho visível ao usuário. Inodes de sistema têm modo `S_IFREG` 0600, `nlink` 1 e subvolume 0.
- **`rdev` (offset 120):** maior (u32) e menor (u32).
- **Formato da área de dados (offset 34):**

| Valor | Formato | Layout dos 320 bytes |
| --- | --- | --- |
| 0 | Sem dados | Dispositivos, FIFOs e sockets; área zerada |
| 1 | Inline | Os bytes do arquivo ou do link; o tamanho vem do campo "tamanho". Arquivo novo e vazio nasce assim |
| 2 | Extents no inode | u16 quantidade, 6 bytes reservados, até 13 extents (A.11) |
| 3 | Árvore de extents | Raiz interna: u16 nível (1 ou mais), u16 quantidade, u32 reservado, até 19 pares (chave u64, endereço u64), 8 bytes reservados |
| 4 | Diretório inline | u16 quantidade, u16 bytes usados, u32 reservado, entradas (A.13) em ordem de chave, cada uma com a chave na frente |
| 5 | Árvore de diretório | Raiz interna, como no formato 3 |
| 6 | Raiz de árvore de sistema | Raiz interna, como no formato 3, para a tabela de subvolumes e a lista de órfãos; o tipo da árvore vem do cabeçalho dos nós. Árvore vazia: nível 1, quantidade 0 |

### A.11 Extent (24 bytes)

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | deslocamento no arquivo, em blocos de 4 KiB | u64 |
| 8 | endereço | u64 |
| 16 | comprimento, em blocos de 4 KiB | u32 |
| 20 | flags: bits 0 a 7 flags (bit 0 = não escrito); bits 8 a 31 época de nascimento (reservada) | u32 |

Um extent nunca atravessa o fim de uma região, então o comprimento é limitado pelo tamanho da região.

Extents de dados de arquivos comuns e de links simbólicos começam alinhados ao bloco de dados e têm tamanho múltiplo dele. Extents de arquivos de sistema são metadados: unidade de 4 KiB, sem esse alinhamento.

### A.12 Nó de árvore B+ (4096 bytes, magic `VBTN`)

Específico do cabeçalho: número de itens (u16, offset 52) e, nas folhas, início da área de registros (u16, offset 54).

- **Nó interno (nível 1 ou mais):** a partir do offset 64, até 252 pares (chave u64, endereço do filho u64), em ordem de chave. A chave de cada par é a menor chave da subárvore.
- **Folha (nível 0):** a partir do offset 64, vetor de itens de 12 bytes (chave u64, posição do registro u16, tamanho do registro u16), em ordem de chave. Os registros ficam no fim do bloco, crescendo para trás. Um registro tem no máximo 2.000 bytes, para que caibam pelo menos dois em toda folha (2 × (2.000 + 12) ≤ 4.032).

| Árvore | Chave | Registro |
| --- | --- | --- |
| Extents | Deslocamento no arquivo | Extent (24 bytes) |
| Diretório | Chave de diretório | Entrada (A.13), sem a chave |
| Grupos de inodes | Bloco inicial do grupo na região | u64 máscara: bit `i` = 1 se o inode `i` do grupo está livre |
| Subvolumes | ID do subvolume | Entrada (A.14) |
| Órfãos | Número do inode | u32 operação (1 apagar, 2 truncar), u32 reservado, u64 tamanho final ou progresso |

### A.13 Diretórios

- **Chave:** `hash47 << 16 | sequência`, com `hash47` = SipHash-2-4(semente, nome) deslocado 17 bits para a direita. Se `hash47` der 0, vale 1. Assim nenhuma chave fica abaixo de 65.536, e os cookies de 0 a 65.535 ficam livres para o `readdir` sintetizar `.` e `..`.
- **Entrada:** número do inode (u64), tipo (u8), tamanho do nome (u8), nome (1 a 255 bytes). No diretório inline, a chave (u64) vem antes.
- **Tipo:** valores tradicionais de `d_type`: 1 FIFO, 2 caractere, 4 diretório, 6 bloco, 8 arquivo, 10 link simbólico, 12 socket.

### A.14 Subvolumes

Entrada de tamanho variável: parte fixa de 96 bytes, seguida do nome, do ponto de montagem e das opções, sem NUL.

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | inode raiz | u64 |
| 8 | estado: 1 ativo, 2 apagando | u8 |
| 9 | tipo: 0 subvolume, 1 snapshot (reservado) | u8 |
| 10 | tamanho do nome (1 a 64) | u8 |
| 11 | reservado | u8 |
| 12 | tamanho do ponto de montagem sugerido (até 1.023) | u16 |
| 14 | tamanho das opções padrão de montagem (até 255) | u16 |
| 16 | blocos usados | u64 |
| 24 | inodes usados | u64 |
| 32 | raiz da lista de mortos (reservado) | u64 |
| 40 | época do snapshot (reservado) | u64 |
| 48 | data de criação | data (16) |
| 64 | reservado | 32 |

O nome de um subvolume usa `[A-Za-z0-9._-]`. O subvolume 0 se chama `root`.

### A.15 GPT

Segue o UEFI: MBR protetor com uma partição do tipo `0xEE`; cabeçalho primário no LBA 1 e 128 entradas de 128 bytes a partir do LBA 2; entradas e cabeçalho de reserva no fim do disco. Na entrada do Vibe FS: tipo `340CE0FB-831E-4607-98EB-45A4EB1CB6D5`, GUID único igual ao `dev_uuid`, primeiro LBA em 1 MiB, atributos zerados e nome `vibefs:<nome>` em UTF-16LE.

### A.16 Região 0 depois do `newfs` (informativo)

Bloco 0, cabeçalho; blocos 1 em diante, mapa de bits; em seguida, um grupo de 64 inodes com os inodes de sistema e o diretório raiz do subvolume 0; depois, os dados dos arquivos de sistema. Nos últimos blocos da última região do último disco, a segunda cópia dos metadados críticos (bloco de inodes de sistema, mapa de regiões, tabela de dispositivos), marcada em uso no mapa de bits dessa região. As posições não são fixas: tudo é encontrado pelas raízes do superbloco e pela tabela de subvolumes.


### A.17 Journal

O log é a extensão do inode de sistema que a entrada 0 da tabela de logs aponta (`l_ino`; `l_size` blocos de 4 KiB). Os campos `l_ckpt_pos`, `l_ckpt_seq` e `l_slot` da entrada ficam em zero (o estado vive no superbloco do journal). Todo bloco do log começa com este cabeçalho de 64 bytes e tem checksum próprio (CRC32C como em A.1, campo `jh_crc` no offset 4, semente do `meta_uuid`):

| Offset | Campo | Tipo |
| --- | --- | --- |
| 0 | magic | u32 |
| 4 | checksum | u32 |
| 8 | sequência (superbloco: última transação aplicada) | u64 |
| 16 | número de imagens | u32 |
| 20 | número de blocos de descritores | u32 |
| 24 | tamanho do log em blocos (superbloco) | u64 |
| 32 | checksum da cadeia (bloco de commit) | u32 |
| 36 | versão (superbloco: 1) | u32 |
| 40 | `meta_uuid` | 16 |
| 56 | reservado | 8 |

Blocos: o 0 é o superbloco (`VJSB`). A transação de sequência `s = última + 1` ocupa, a partir do bloco 1: `nd` blocos de descritores (`VJTX`; a partir do offset 64, até 504 endereços de bloco `u64` cada; `nd = ceil(n / 504)`), as `n` imagens e o bloco de commit (`VJCM`), cujo `jh_chain` é o CRC32C (semente do `meta_uuid`, invertido no fim) dos descritores e das imagens. A transação só vale se o superbloco está íntegro, os descritores e o commit têm a sequência `s`, `n` e `nd` coerentes, e a cadeia confere. Replay: grava as imagens nos endereços, flush e grava no superbloco a sequência `s`.

### Limites conhecidos (fase 2)

- **Journal pequeno.** Uma transação (um `sync`) cabe inteira no log. Com um journal de poucos blocos (o `mkfs` aceita 64 no mínimo) o cache antecipa o commit ao passar de um quarto da capacidade, mas um conjunto de blocos sujos maior que o log divide a transação em duas; a atomicidade passa a valer por parte, e a montagem avisa. Os tamanhos de journal que o `newfs` escolhe por omissão não chegam perto disso.
- **Remoção de disco.** Uma região que está sendo esvaziada não recebe blocos novos, mas aceita as liberações que chegam (a região só fecha de verdade quando é aposentada). Os discos que saíram continuam na tabela de dispositivos, sem dispositivo; `grow` pula esses membros.
- **fsck_vibefs.** Com problemas estruturais (diretório que não se lê ou não se alcança) os contadores de link e o `lost+found` não são refeitos: eles vêm de uma varredura a partir das raízes, e uma varredura incompleta daria contagens menores que a verdade. A ferramenta avisa e deixa o namespace como está. Recusa disco montado (NetBSD) e sistema cujo heartbeat se mexe.
- **Subvolume apagado.** A remoção anda uma entrada por vez, cada uma em sua transação e em seu portão, e sem limite de profundidade; um registro cuja raiz aponta para um inode que não é a raiz dele só perde o registro.
