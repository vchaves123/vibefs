# tools/

Ferramentas de usuário: `newfs_vibefs` (criar), `vibefsdebug` (inspecionar
e conferir) e, mais tarde, `mount_vibefs`, `vibefsctl` e `fsck_vibefs`.

Todas são geradas em `build/` por `make`.

## newfs_vibefs

    build/newfs_vibefs -n nome [-b bloco] [-r região] [-S setor] [-c tamanho] \
        [-u uid:gid] [-M] [-f] imagem...

Nesta versão só aceita arquivos de imagem, cada um tratado como disco
inteiro, com GPT próprio. Exemplo: dois discos de 2 GiB criados na hora,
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
