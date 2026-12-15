# core/

Núcleo portátil do Vibe FS em C11: formato no disco, árvores B+, alocador,
diretórios, inodes, cache de metadados e journal. Não chama o sistema
operacional diretamente; tudo passa pela interface da camada de SO.

Inodes em memória, atributos, lista de órfãos e dados de arquivo (leitura,
gravação, truncamento, `fallocate`): `vibefs_inode.h` (interface),
`vibefs_inode.c`, `vibefs_file.c` e `vibefs_inode_priv.h` (interno).

Diretórios (`lookup`, criar arquivo, diretório, link simbólico e dispositivo,
`link`, `unlink`, `rmdir`, `rename`, `readdir` com cookies estáveis) sobre os
inodes: `vibefs_dir.h` e `vibefs_dir.c`. Uma trava de nomes por montagem
(`ix_nslock`) serializa as alterações.

Operações para os clientes do núcleo (NetBSD, `rump_vibefs`, FUSE), com
credenciais e permissões POSIX, arquivos abertos, identificadores NFS,
`statvfs` e o estado só leitura de um disco que sai (R30): `vibefs_vfs.h`
(interface e regras) e `vibefs_vfs.c`.

Segunda cópia dos metadados críticos da região 0 (R31: bloco de inodes de
sistema, mapa de regiões e tabela de dispositivos): onde fica, como se grava
(original, flush, cópia, flush), como se lê (a cópia válida de versão maior,
inode por inode) e o reparo: `vibefs_crit.h` (regras) e `vibefs_crit.c`.
`vibefs_fs_read` e `vibefs_fs_write` de um bloco crítico passa por ele; o
`newfs` grava a cópia, a montagem de gravação repara e o `vibefs_check` confere.

O `vibefsctl` está em `vibefs_ctl.h` e `vibefs_ctl.c`: `vibefs_scan` (agrupa os discos por `fs_uuid`, sem gravar), `vibefs_mount_grow` e `vibefs_grow_offline` (disco novo e disco que cresceu, com a ordem de escritas descrita no cabeçalho), e `vibefs_recreate` (identidade nova, retomável); o canal de controle do daemon fica em `os/user/vibefs_ctlsock.[ch]`. Todo
