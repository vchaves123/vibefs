# Pesquisa: remover disco ou encolher com o sistema em uso

Feita em 24/12/2026. Os links foram abertos por agentes de pesquisa e um segundo agente conferiu as
afirmações principais. Nada foi executado: é leitura de código e de documentação.

## As três famílias de solução

| Família | Como funciona | Quem usa |
|---|---|---|
| Reescrever os ponteiros | Cada bloco muda de endereço e tudo que apontava para ele é corrigido | btrfs (clássico), bcachefs, HAMMER1, NetBSD LFS, F2FS, resize_ffs (só desmontado) |
| Tabela de encaminhamento | O endereço antigo continua valendo; uma tabela diz onde o dado está agora | OpenZFS (remoção de disco), btrfs "remap tree" (experimental), NILFS2 (nativo), WAFL (desfragmentação) |
| Espelhar por baixo | O bloco é copiado com escrita nos dois lugares; o sistema de arquivos nem percebe | LVM pvmove, btrfs device replace, Aqueduct |

O Vibe FS hoje usa a terceira quando há região vazia, e a primeira quando não há.

## Sistemas com código aberto

| Sistema | Faz o quê, com o sistema em uso | Licença | Código |
|---|---|---|---|
| OpenZFS | Remove um disco inteiro (não encolhe um disco) | CDDL-1.0 | [vdev_removal.c](https://raw.githubusercontent.com/openzfs/zfs/master/module/zfs/vdev_removal.c), [vdev_indirect.c](https://raw.githubusercontent.com/openzfs/zfs/master/module/zfs/vdev_indirect.c), [vdev_indirect_mapping.c](https://raw.githubusercontent.com/openzfs/zfs/master/module/zfs/vdev_indirect_mapping.c) |
| btrfs | Remove disco e encolhe | GPL-2.0 | [relocation.c](https://raw.githubusercontent.com/torvalds/linux/master/fs/btrfs/relocation.c), [volumes.c](https://raw.githubusercontent.com/torvalds/linux/master/fs/btrfs/volumes.c) |
| btrfs remap tree | O mesmo, com tabela; experimental, a partir do Linux 7.0 | GPL-2.0 | os mesmos arquivos ([artigo da proposta](https://lwn.net/Articles/1021452/)) |
| bcachefs | Esvazia e remove disco; não encolhe um disco | GPL-2.0 | [fs/data](https://raw.githubusercontent.com/koverstreet/bcachefs-tools/master/fs/data/migrate.rs) |
| HAMMER1 (DragonFly) | Remove volume | BSD 3 cláusulas | [hammer_volume.c](https://raw.githubusercontent.com/DragonFlyBSD/DragonFlyBSD/master/sys/vfs/hammer/hammer_volume.c), [hammer_reblock.c](https://raw.githubusercontent.com/DragonFlyBSD/DragonFlyBSD/master/sys/vfs/hammer/hammer_reblock.c) |
| NetBSD LFS | Encolhe montado | BSD | [lfs_vfsops.c](https://raw.githubusercontent.com/NetBSD/src/trunk/sys/ufs/lfs/lfs_vfsops.c), [lfs_kclean.c](https://raw.githubusercontent.com/NetBSD/src/trunk/sys/ufs/lfs/lfs_kclean.c), [man](https://man.netbsd.org/resize_lfs.8) |
| F2FS | Encolhe pelo fim; congela na fase final | GPL-2.0 | [gc.c](https://raw.githubusercontent.com/torvalds/linux/master/fs/f2fs/gc.c) |
| NILFS2 | Encolhe pelo fim | GPL | [nilfs-resize.c](https://raw.githubusercontent.com/nilfs-dev/nilfs-utils/master/sbin/nilfs-resize.c) |

Não encolhem em uso: ext4, XFS (só o espaço já livre do fim, experimental), JFS do Linux, GFS2, OCFS2,
ReiserFS, HAMMER2, UFS.

Para um projeto BSD: o código GPL e CDDL serve só de referência de ideia; nada pode ser copiado.

## Os dois desenhos que mais interessam

### OpenZFS: tabela de encaminhamento

1. Para de alocar no disco que sai.
2. Uma thread copia os trechos ocupados, em ordem de posição, sem olhar para arquivos.
3. Grava uma tabela "posição antiga → lugar novo". Nenhum ponteiro é reescrito.
4. Liberações que chegam durante a cópia têm três casos: já copiado, em cópia, ainda não copiado.
5. Depois da queda, retoma de onde parou.

Custos: a tabela fica na memória para sempre; há uma rotina que a enxuga quando os dados são apagados.
Não funciona se houver raidz.

### btrfs: reescrita de ponteiros, e a mudança para tabela

O clássico marca a área de origem como somente leitura, copia, e corrige cada ponteiro usando
"referências reversas" (de cada bloco para quem o usa). É lento e há relatos antigos de laços sem fim.
A proposta do "remap tree" troca isso por uma tabela. A proposta estimava até 30 s, no pior caso, para
preparar um grupo de 1 GiB.

## Artigos e documentos

- Macko, Seltzer, Smith, [Tracking Back References in a Write-Anywhere File System](https://static.usenix.org/events/fast10/tech/full_papers/macko.pdf), FAST 2010.
- Kesavan e outros, [Storage Gardening](https://www.usenix.org/system/files/fast19-kesavan.pdf), FAST 2019: relocação por indireção no WAFL.
- Lu, Alvarez, Wilkes, [Aqueduct: online data migration with performance guarantees](https://static.usenix.org/events/fast02/full_papers/lu/lu.pdf), FAST 2002: como limitar a velocidade da cópia.
- Jiao e outros, [The Design and Implementation of a Capacity-Variant Storage System](https://www.usenix.org/system/files/fast24-jiao.pdf), FAST 2024: compara três formas de encolher, em SSD.
- Dilger, [Online ext2 and ext3 Filesystem Resizing](https://kernel.org/doc/ols/2002/ols2002-pages-117-129.pdf), OLS 2002: por que não encolher.
- [Projeto do fsck online do XFS](https://docs.kernel.org/filesystems/xfs/xfs-online-fsck-design.html): trata do que falta para o XFS encolher.
- [zpool-remove(8)](https://openzfs.github.io/openzfs-docs/man/master/8/zpool-remove.8.html) e [pull request original da remoção no ZFS](https://github.com/openzfs/openzfs/pull/251).

## O que não foi encontrado

- Tempo máximo de parada medido ou garantido, em qualquer um deles.
- Artigo revisado por pares específico sobre encolher um sistema de arquivos comum em disco.
- Palestras do OpenZFS sobre remoção de disco: localizadas, mas não lidas.
