# os/netbsd

O Vibe FS no NetBSD: a camada de SO do núcleo para o kernel e o rump, os ganchos
do VFS (vfsops e vnodeops), o `mount_vibefs` e o `rump_vibefs`. O mesmo código
vira componente rump (`librumpfs_vibefs`, etapa 4a) e módulo do kernel
(`vibefs.kmod`, etapa 4b, em `vibefs_kmod/`).

## Arquivos

| Arquivo | O que é |
|---|---|
| `vibefs_os_nb.c` | `core/vibefs_os.h` no kernel: memória (`kmem`), travas (`mutex`, `rwlock`, `condvar`), threads (`kthread`), tempo (`nanotime`), aleatório (`cprng`), mensagens (`printf`) e discos (buffers de `MAXPHYS` direto para a rotina de estratégia do disco, até 16 por pedido, sem o buffer cache do dispositivo; `vn_rdwr` para imagem em arquivo) |
| `vibefs_os_types.h` | tipos da camada de SO (mutex, rwlock, cond, thread) para o kernel |
| `include/` | `stdint.h`, `stddef.h` e `stdarg.h` que mandam para `<sys/...>`: o núcleo é escrito contra os cabeçalhos padrão e o kernel não os tem |
| `vibefs_nb.h` | estruturas da montagem e do nó do vnode; ordem das travas |
| `vibefs_kmod/` | Makefile (`bsd.kmodule.mk`) do módulo `vibefs.kmod`, com os mesmos fontes |
| `vibefs_vfsops.c` | `mount`, `unmount`, `root`, `statvfs`, `sync`, `vget`, `loadvnode`, `fhtovp`, `vptofh`, módulo |
| `vibefs_vnops.c` | operações de vnode e as tabelas (normal, dispositivo, fifo) |
| `uapi/vibefs_args.h` | o argumento de `mount(2)` (`struct vibefs_args`) |
| `mount_vibefs/` | `mount_vibefs(8)` (com a varredura R25 dos discos) e o parser de argumentos que o `rump_vibefs` divide |
| `rump_vibefs/` | `rump_vibefs(8)`, no estilo do `rump_ffs` |
| `librumpfs_vibefs/` | Makefile do componente rump |
| `Makefile.nbsrcs` | lista dos fontes do núcleo usados no kernel e no rump (tudo menos `vibefs_ctl.c`) |

## Compilar (precisa de `/usr/src` do NetBSD 11, com `sys` e os Makefiles do rump)

Fora da árvore do NetBSD, com `USETOOLS=no` e um diretório de objetos
próprio. O Makefile portátil da raiz continua sendo para o resto do projeto
(`make`, `make test`) e não toca nesta árvore.

```sh
cd os/netbsd
mkdir -p /tmp/o/lib /tmp/o/mount /tmp/o/rump

# o componente rump: precisa da biblioteca compartilhada (a estática perde o
# construtor do módulo no link e a montagem dá ENODEV)
(cd librumpfs_vibefs && MAKEOBJDIR=/tmp/o/lib make USETOOLS=no MKPROFILE=no MKDEBUGLIB=no)

# o mount_vibefs(8)
(cd mount_vibefs && MAKEOBJDIR=/tmp/o/mount make USETOOLS=no MKMAN=no)

# o rump_vibefs(8): LIBVIBEFSDIR diz onde está a lib recém-feita
(cd rump_vibefs && MAKEOBJDIR=/tmp/o/rump make USETOOLS=no MKMAN=no \
    LIBVIBEFSDIR=/tmp/o/lib)

export LD_LIBRARY_PATH=/tmp/o/lib   # para o rump_vibefs achar o módulo
```

`NETBSDSRCDIR` (padrão `/usr/src`) diz onde estão os fontes do sistema.
Com `make install` em cada diretório (como root) os programas vão para
`/sbin/mount_vibefs` e `/usr/sbin/rump_vibefs`.

## Usar

```sh
newfs_vibefs -n dados -c 1g /var/tmp/vibefs.img       # do Makefile portátil
rump_vibefs /var/tmp/vibefs.img /mnt                  # em user space
umount /mnt

modload /caminho/vibefs.kmod                        # o módulo do kernel
mount_vibefs /dev/wd1a /mnt                           # no kernel
vnconfig vnd0 /var/tmp/vibefs.img                     # imagem: pelo vnd(4)
mount_vibefs /dev/vnd0d /mnt                          # o disco inteiro, não o wedge
sysctl vfs.vibefs                                     # mounts, vnodes, kmem
umount /mnt && modunload vibefs
mount_vibefs -o ro,degraded /dev/wd1a /mnt            # com discos faltando
```

Vários discos: `rump_vibefs d1.img d2.img /mnt` (todos na linha de comando);
`mount_vibefs /dev/wd1a /mnt` acha os outros discos do mesmo sistema de
arquivos sozinho (varredura dos rótulos, como `vibefsctl scan`); `-o noscan`
desliga isso e `-o dev=/dev/wd2a` acrescenta um à mão. O kernel nunca varre:
monta exatamente a lista que recebe.

Opções: `ro`, `degraded`, `force`, `sysvgroups` (arquivo novo toma o grupo de
quem cria, não o do diretório), `noscan`, `dev=`, `cache=MiB`, `cachemin=`, `cachemax=`, `subvol=N`,
`sector=N`, `cio` (todo arquivo com I/O concorrente; por arquivo, use
`vibefsctl cio on`) e as do `mount(8)` (`noatime`, `relatime`...).

## Testar (como root, no NetBSD)

```sh
# faça antes o build portátil (make) para ter newfs_vibefs e vibefsdebug
sh tests/netbsd/test_rump_vibefs.sh build /tmp/o/rump/rump_vibefs

# a bateria tests/fs/vfs do NetBSD com o vibefs (copia de /usr/src/tests/fs)
sh tests/netbsd/build_atf_vfs.sh /tmp/vfstest /tmp/o/lib
VIBEFS_NEWFS=$PWD/build/newfs_vibefs sh tests/netbsd/run_atf_vfs.sh /tmp/vfstest
```

Resultado na máquina de desenvolvimento (NetBSD 11.1, amd64): 516 verificações
do primeiro; os 74 casos `vibefs_*` do segundo, os 8 `t_rwtoro` inclusive.
`make test-rump` roda os dois, nessa ordem.

### Módulo do kernel

```sh
# build (fora da árvore; precisa de /usr/src)
(cd os/netbsd/vibefs_kmod && MAKEOBJDIR=/tmp/o/kmod make USETOOLS=no MKMAN=no)
(cd os/netbsd/mount_vibefs && MAKEOBJDIR=/tmp/o/mount make USETOOLS=no MKMAN=no)

# como root; um defeito no módulo pode parar a máquina (use uma VM)
sh tests/netbsd/test_kmod_vibefs.sh build /tmp/o/kmod/vibefs.kmod /tmp/o/mount/mount_vibefs
VIBEFS_NATIVE=/tmp/o/mount/mount_vibefs sh tests/netbsd/test_rump_vibefs.sh build -
sh tests/netbsd/check_kmod_stack.sh
```

`make test-kmod` roda o primeiro e o último. O primeiro faz `modload` e
`modunload` quatro vezes, monta imagens pelo `vnd`, estressa (`fsx_vibefs`,
`cp -R`, `tar`, `mv`, `mmap`), desmonta, remonta, confere com
`vibefsdebug check` e exige que `vfs.vibefs.mounts`, `vnodes` e `kmem` voltem a
zero.

## Limites desta etapa

- Pilha: o quadro de cada função do módulo é limitado a 2048 bytes (o build
  recusa mais) e a cadeia estática mais funda do grafo de chamadas a 4608
  (`check_kmod_stack.sh`). Chamadas por ponteiro (E/S do disco) e o uso em
  execução não foram medidos: o `GENERIC` não tem `KSTACK_CHECK`, `DIAGNOSTIC`
  nem `LOCKDEBUG`, e os testes do módulo rodaram sem eles.
- O canal do `vibefsctl` (ioctl) não existe no NetBSD, só o socket do Linux.
- Uma imagem com GPT ganha um wedge no `vnd`; montar o disco inteiro e o
  wedge ao mesmo tempo não é impedido. Monte só o `vnd0d`.
- A bateria ATF `tests/fs/vfs` é do rump; no kernel vale o
  `test_rump_vibefs.sh` com `VIBEFS_NATIVE`.
- Leitura, escrita e mmap passam pelo cache de páginas, com gravação por trás:
  sem fsync, o dado recente pode se perder numa queda, como no FFS. Ver
  "Caminho de escrita com cache" na especificação.
- `mount -u` de leitura e escrita para só leitura (e o contrário) funciona
  (`mount_vibefs -o update,ro`, `-o update,rw`; `IMNT_CAN_RWTORO`). Para só
  leitura, arquivo aberto para escrita ou apagado e aberto dá `EBUSY` (como o
  ffs); para leitura e escrita, a montagem degradada dá
  `EROFS`. Ver "Troca de modo de uma montagem" na especificação.
- A varredura de discos reais do `mount_vibefs` (vários discos) só foi
  exercitada por imagens em `vnd`.
- O tempo de um nó de dispositivo ou fifo não muda com o uso.
- As permissões vêm só do núcleo (`vibefs_vfs_*`), sem passar por `kauth`
  de vnode (secmodel, securelevel).
