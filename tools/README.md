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
