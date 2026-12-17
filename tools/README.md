# tools/

Ferramentas de usuário: `newfs_vibefs` (criar), `vibefsdebug` (inspecionar
e conferir), `vibefsctl` (varrer, crescer e recriar), `mount_vibefs` (Linux, FUSE) e, mais tarde, `fsck_vibefs`.

Todas são geradas em `build/` por `make`.

## newfs_vibefs

    build/newfs_vibefs -n nome [-b bloco] [-r região] [-S setor] [-c tamanho] \
        [-u uid:gid] [-M] [-f] imagem_ou_disco...

Aceita arquivos de imagem e discos (dispositivo de bloco ou de caractere),
cada um tratado como disco inteiro, com GPT próprio. O tamanho e o setor
de um disco vêm do sistema (`-c` só vale para imagem). Um disco montado
(no NetBSD, também pelo nome do par bloco e bruto, `ld2d` e `rld2d`) é
recusado; um disco com tabela de partição ou sistema de arquivos só é
formatado com `-f`. Só grava os metadados: formatar um disco de 100 GiB
leva uma fração de segundo. Exemplo: dois discos de 2 GiB criados na hora,
com regiões de 256 MiB:

    build/newfs_vibefs -n teste -r 256m -c 2g disco0.img disco1.img

## vibefsdebug

    build/vibefsdebug [-S setor] imagem... [comando [args]]

Mostra as estruturas e confere o sistema de arquivos, sem gravar
nas imagens (a não ser com `critical -r`, abaixo). Os discos podem vir em
qualquer ordem. Sem comando, mostra o resumo (`summary`). Exemplos com o sistema de arquivos acima:

    build/vibefsdebug disco1.img disco0.img
    build/vibefsdebug disco0.img disco1.img check
    build/vibefsdebug disco0.img disco1.img inode 0:5.0
    build/vibefsdebug disco0.img gpt

`critical [-r]` mostra as duas cópias dos metadados críticos da região 0 e o
estado de cada uma; com `-r` (o único comando que grava, e só essas cópias;
com o sistema de arquivos desmontado) regrava a que perdeu.

`build/vibefsdebug` sem argumentos lista os comandos. Código de saída: 0
sucesso, 1 o `check` achou problemas, 2 erro de uso, de E/S ou nenhum
rótulo legível.

## vibefsctl

    build/vibefsctl scan [-pv] [-S setor] [disco...]
    build/vibefsctl grow [-NUfp] [-S setor] [-s socket] [-a disco]... alvo...
    build/vibefsctl recreate [-Nfp] [-n nome] [-S setor] disco...
    build/vibefsctl help

- **scan** lista os sistemas de arquivos que os discos formam, sem gravar: discos presentes e faltando, duplicatas (cópia do storage), cópia de snapshot, recreate que não terminou, gerações diferentes, sujo. Sem discos nomeados, no Linux olha os discos da máquina. `-p`: uma linha por fato, campos separados por tab; `-v`: também o que não é Vibe FS.
- **grow** dá mais espaço: `-a disco` acrescenta um disco em branco (`-f` toma um que tem outra coisa); disco membro que cresceu (LUN, ou `truncate` numa imagem) é relido e o espaço novo usado. Montado: `grow /mnt -a disco` (o daemon do `mount_vibefs` faz, por um socket Unix; `-s` nomeia o socket). Desmontado: `grow disco... -a novo` (todos os discos do sistema de arquivos). `-N` só mostra o plano; `-U` termina um grow interrompido.
- **recreate** dá identidade nova (`fs_uuid`, `dev_uuid`, nome) a uma cópia feita pelo storage, para o original e a cópia montarem na mesma máquina; todos os discos da cópia, desmontados. `-n` dá o nome; pode ser repetido se cair no meio.

Exemplo, imagens `a.img` e `b.img` (um sistema de arquivos de dois discos) e um disco novo `n.img`:

    build/vibefsctl scan a.img b.img n.img
    build/vibefsctl grow -N -a n.img a.img b.img
    build/vibefsctl grow -a n.img a.img b.img

Código de saída: 0 sucesso, 1 falhou ou foi recusado (nada gravado, exceto o que o texto de erro disser), 2 uso. As regras e a ordem das escritas estão em `docs/arquitetura.md`, "Aumentar" e "Canal de controle".

## mount_vibefs (Linux)

    build/mount_vibefs [-dfhr] [-o opções] disco... ponto

Gerado por `make fuse` (precisa de libfuse 3 e `pkg-config`), não por `make`. Monta uma ou várias imagens (em qualquer ordem) por FUSE, como daemon; `-f` fica em primeiro plano. Opções: `ro`, `degraded`, `force`, `noatime`, `relatime`, `allow_other`, `foreground`, `debug` e outras (ver `-h` e `docs/arquitetura.md`, "Driver FUSE"). Desmonta com `fusermount3 -u ponto` ou com `SIGTERM`/`SIGINT`/`SIGHUP` no daemon. Código de saída: 0 sucesso, 1 erro de montagem, 2 uso.
