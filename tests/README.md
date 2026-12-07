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
| `test_newfs.sh` | `newfs_vibefs` pela linha de comando e o GPT visto pelo `sfdisk` |
| `test_vibefsdebug.sh` | Todos os comandos do `vibefsdebug` e seus códigos de saída |
| `test_matrix.sh` | Matriz de bloco de dados × região, com um e com três discos, validada pelo `vibefsdebug` |

Os scripts recebem o diretório do build como argumento e usam `$TMPDIR`
(padrão `/tmp`) para as imagens, que são arquivos esparsos.
