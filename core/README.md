# core/

Núcleo portátil do Vibe FS em C11: formato no disco, árvores B+, alocador,
diretórios, inodes, cache de metadados e journal. Não chama o sistema
operacional diretamente; tudo passa pela interface da camada de SO.

Inodes em memória, atributos, lista de órfãos e dados de arquivo (leitura,
gravação, truncamento, `fallocate`): `vibefs_inode.h` (interface),
`vibefs_inode.c`, `vibefs_file.c` e `vibefs_inode_priv.h` (interno).
