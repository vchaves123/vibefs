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
| `test_inode` | Inodes em memória e dados do arquivo: atributos e erros de `get`, inline (320/321 bytes) e volta, extents no inode, árvore (14º extent, nível interno, volta com até 10), junção de extents, buracos, `fallocate` e extents não escritos com bloco de dados de 4 e de 64 KiB, resto do bloco zerado ao diminuir e aumentar, apagar com última referência, lista de órfãos (queda e nova montagem, truncamento interrompido, registros errados descartados, centenas de registros), falta de espaço (inclusive a conversão para árvore desfeita), erros de E/S (escrita, leitura, inode que não grava e `flush` depois), dano que o `vibefs_check` precisa achar (e o que não deve acusar), modelo aleatório com arquivo em memória conferido no disco, e várias threads |
| `test_alloc` | Alocador: liberação adiada até o `sync` (e na hora para bloco recém-alocado), alinhamento de dados e preenchimento de blocos de dados já usados, troca de região, falta de espaço, grupos de inodes criados e devolvidos, gerações em lotes, depois de queda e acima de 32 bits, resumo refeito depois de queda, cabeçalho corrigido pelo mapa de bits, bloco danificado do resumo refeito, montagem forçada que falha deixando os rótulos sujos, versão que não volta com cópia antiga, busca que dá a volta sem partir um trecho, grupo e folha da árvore de inodes que ficam perdidos quando o cabeçalho não pode ser gravado (e rótulos sujos na desmontagem), região com a árvore de grupos danificada deixada de lado (na montagem e no uso), árvore ilegível só por ora que não tira a região de uso, desfazer de uma mudança da árvore que segue a raiz nova, trecho curto na região do alvo, região sem contadores lida no uso, cabeçalho de região corrigido na montagem forçada, erro de leitura numa região que passa para a seguinte, cabeçalho ilegível depois de queda lido no `sync`, bloco do resumo com campo errado refeito, empate de regiões, limite de blocos livres para criar um grupo, modelo aleatório conferido no disco e com `vibefs_check`, várias threads |
| `test_newfs.sh` | `newfs_vibefs` pela linha de comando e o GPT visto pelo `sfdisk` |
| `test_vibefsdebug.sh` | Todos os comandos do `vibefsdebug` e seus códigos de saída |
| `test_matrix.sh` | Matriz de bloco de dados × região, com um e com três discos, validada pelo `vibefsdebug` |

Os scripts recebem o diretório do build como argumento e usam `$TMPDIR`
(padrão `/tmp`) para as imagens, que são arquivos esparsos.
