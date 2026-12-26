# Vibe FS

Sistema de arquivos POSIX para NetBSD (módulo do kernel e rump) e Linux
(FUSE), com licença BSD. Começa numa máquina só e cresce até vários
servidores compartilhando os mesmos discos, sem mudar o formato.

A especificação oficial está em [docs/arquitetura.md](docs/arquitetura.md).

## Organização

| Pasta | Conteúdo |
| --- | --- |
| `core/` | Núcleo portátil em C: formato, árvores B+, alocador, journal |
| `os/` | Camadas de sistema operacional; `os/user/` para espaço de usuário |
| `tools/` | `newfs_vibefs`, `vibefsdebug` e demais ferramentas |
| `tests/` | Testes do núcleo e das ferramentas |
| `docs/` | Especificação e documentação |

## Compilar e testar

Precisa de um compilador C11 (gcc ou clang) e de GNU make ou BSD make.

    make                # compila em build/
    make test           # testes no build normal e com ASan e UBSan
    make test-all       # repete com gcc e clang, GNU make e bmake
    make CC=clang test  # escolhe o compilador
    make clean

No NetBSD, só com o sistema base (gcc e BSD make), use `make test`. O
`test-all` precisa de clang e gmake do pkgsrc: `make test-all
MAKES="make gmake"`. O AddressSanitizer do NetBSD não roda com ASLR; o
build de teste marca seus próprios programas com `paxctl +a`, sem mudar
a configuração do sistema. Os testes criam imagens esparsas grandes em
`$TMPDIR` (padrão `/tmp`); o tmpfs do NetBSD recusa arquivos maiores que
ele, então aponte `TMPDIR` para um sistema de arquivos em disco, por
exemplo `TMPDIR=$HOME/tmp make test`.

### Linux (FUSE)

Precisa do libfuse 3 e de `pkg-config`:

    make fuse           # compila mount_vibefs em build/
    make test-fuse      # monta de verdade, roda fsx e stress próprios

### NetBSD (rump e módulo do kernel)

Precisa de `/usr/src` com o `sys`. Os passos (rump, `mount_vibefs`,
`vibefs.kmod`) e os testes como root estão em
[os/netbsd/README.md](os/netbsd/README.md); em resumo, `make test-rump` roda
a bateria `tests/fs/vfs` do NetBSD e `make test-kmod` carrega o módulo.
Atenção: o módulo roda no kernel; um defeito dele pode parar a máquina.

## Estado

Fase 1 (nó único): pronta. Formato, núcleo, `newfs_vibefs`,
`vibefsdebug`, `vibefsctl`, driver FUSE e driver NetBSD (rump e kernel),
inclusive a troca entre leitura e escrita e só leitura numa montagem. O
journal da fase 2 é obrigatório: o `newfs_vibefs` sempre o faz, um sistema
sem journal não é montado e o `fsck_vibefs` repara um journal danificado.
Ficam para
depois atributos estendidos e ACLs, `RENAME_EXCHANGE` e o
cluster (fase 3). O que está feito, o que não está e os limites conhecidos
estão em "Estado da fase 1" na [especificação](docs/arquitetura.md).

## Licença

BSD de 2 cláusulas; veja [LICENSE](LICENSE).
