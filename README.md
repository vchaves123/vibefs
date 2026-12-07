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

## Licença

BSD de 2 cláusulas; veja [LICENSE](LICENSE).
