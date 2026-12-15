# os/netbsd

O Vibe FS no NetBSD: a camada de SO do núcleo para o kernel e o rump, os ganchos
do VFS (vfsops e vnodeops), o `mount_vibefs` e o `rump_vibefs`. O mesmo código
vira componente rump (`librumpfs_vibefs`, etapa 4a, pronta) e módulo do kernel
(etapa 4b, ainda não).

## Arquivos

| Arquivo | O que é |
|---|---|
| `vibefs_os_nb.c` | `core/vibefs_os.h` no kernel: memória (`kmem`), travas (`mutex`, `rwlock`, `condvar`), threads (`kthread`), tempo (`nanotime`), aleatório (`cprng`), mensagens (`printf`) e discos (`vn_rdwr` sobre o vnode do disco ou da imagem) |
| `vibefs_os_types.h` | tipos da camada de SO (mutex, rwlock, cond, thread) para o kernel |
| `include/` | `stdint.h`, `stddef.h` e `stdarg.h` que mandam para `<sys/...>`: o núcleo é escrito contra os cabeçalhos padrão e o kernel não os tem |
| `vibefs_nb.h` | estruturas da montagem e do nó do vnode; ordem das travas |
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

mount_vibefs /dev/wd1a /mnt                           # no kernel (etapa 4b)
mount_vibefs -o ro,degraded /dev/wd1a /mnt            # com discos faltando
```

Vários discos: `rump_vibefs d1.img d2.img /mnt` (todos na linha de comando);
`mount_vibefs /dev/wd1a /mnt` acha os outros discos do mesmo sistema de
arquivos sozinho (varredura dos rótulos, como `vibefsctl scan`); `-o noscan`
desliga isso e `-o dev=/dev/wd2a` acrescenta um à mão. O kernel nunca varre:
monta exatamente a lista que recebe.

Opções: `ro`, `degraded`, `force`, `sysvgroups` (arquivo novo toma o grupo de
quem cria, não o do diretório), `noscan`, `dev=`, `cache=MiB`, `subvol=N`,
`sector=N` e as do `mount(8)` (`noatime`, `relatime`...).

## Testar (como root, no NetBSD)

```sh
# faça antes o build portátil (make) para ter newfs_vibefs e vibefsdebug
sh tests/netbsd/test_rump_vibefs.sh build /tmp/o/rump/rump_vibefs

# a bateria tests/fs/vfs do NetBSD com o vibefs (copia de /usr/src/tests/fs)
sh tests/netbsd/build_atf_vfs.sh /tmp/vfstest /tmp/o/lib
VIBEFS_NEWFS=$PWD/build/newfs_vibefs sh tests/netbsd/run_atf_vfs.sh /tmp/vfstest
```

Resultado na máquina de desenvolvimento (NetBSD 11.1, amd64): 516 verificações
do primeiro; 66 dos 74 casos `vibefs_*` do segundo (os 8 que falham são os
`t_rwtoro`, falha esperada: `run_atf_vfs.sh` os conta à parte, ver abaixo).
`make test-rump` roda os dois, nessa ordem.

## Limites desta etapa

- O módulo do kernel (4b) não existe; o código é o mesmo, falta o Makefile e
  o teste em kernel de verdade. Uso de pilha do núcleo em kernel ainda não foi
  medido.
- Leitura e escrita são diretas pelo núcleo; as páginas só existem para mmap e
  exec. UBC completo (bmap, extents) fica para o módulo.
- `mount -u` de leitura e escrita para só leitura (e o contrário) retorna
  `EOPNOTSUPP`: o núcleo fixa o modo na montagem (por isso os `t_rwtoro` falham).
- O `mount_vibefs` só foi rodado até o `mount(2)`, que sem o módulo do kernel
  responde "Operation not supported by device"; a varredura de discos reais
  não foi exercitada.
- O tempo de um nó de dispositivo ou fifo não muda com o uso.
- As permissões vêm só do núcleo (`vibefs_vfs_*`), sem passar por `kauth`
  de vnode (secmodel, securelevel).
