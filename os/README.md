# os/

Camadas finas de sistema operacional abaixo do núcleo: E/S de bloco,
travas, memória, tempo, threads e números aleatórios.

- `user/`: espaço de usuário (POSIX), sobre arquivo de imagem ou disco.
  Usada pelas ferramentas, pelos testes e pelo driver FUSE.
- `fuse/`: driver FUSE do Linux.
- `netbsd/`: camada de SO, `vfsops` e `vnodeops` do NetBSD (kernel e rump),
  `mount_vibefs`, `rump_vibefs` e as instruções de build contra `/usr/src`
  (`os/netbsd/README.md`). Tem Makefiles do BSD próprios: o Makefile da raiz
  não os usa.
