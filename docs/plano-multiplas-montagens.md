# Plano: montar vários subvolumes ao mesmo tempo

É só o plano. Nada no repositório foi alterado. Tudo abaixo vem de **leitura de código** (nosso e do NetBSD 11.1, este em `sys/`). Nenhum cenário de falha foi reproduzido. A única coisa já vista na prática é o "Device busy".

## Termos

- **Subvolume**: uma árvore de pastas separada dentro do sistema de arquivos. O raiz é o subvolume 0.
- **Montagem**: um diretório mostrando um subvolume.
- **Instância** (nome deste plano): o que precisa existir uma vez só por sistema de arquivos (discos abertos, journal, cache, alocador).
- **Journal**: diário de alterações, usado depois de uma queda.

## Como é hoje

Só **uma montagem** por sistema de arquivos, e o raiz conta como uma. Quem recusa é o nosso código (`os/netbsd/vibefs_os_nb.c:779-781`, `:813-820`), e a especificação registra isso como adiado (`docs/arquitetura.md:515`). Cada montagem cria a própria instância (`core/vibefs_vfs.c:384`), e duas instâncias no mesmo disco destruiriam os dados.

## 1. Como ficaria para quem usa

```sh
mount_vibefs -o subvol=home /dev/ld1e /home
mount_vibefs -o subvol=logs /dev/ld1e /var/log/app
mount_vibefs /dev/ld1e /mnt/raiz     # se e quando quiser
umount /home                         # os outros continuam
```

- O `df` mostra em cada linha o espaço do sistema **inteiro**. Somar conta em dobro.
- `mv` entre subvolumes vira copiar e apagar (`rename` e link físico já são recusados: `core/vibefs_dir.c:1197`, `:1432`).
- Desmonte pelo diretório, não pelo nome do disco.

## 2. Suas duas perguntas

**O raiz precisa ser montado primeiro?** Não. Ele precisa ser lido do disco, não montado. Hoje já se monta um subvolume sozinho.

**Os outros precisam ficar embaixo do raiz?** Também não.

| Opção | Efeito |
|---|---|
| A. Sem exigência (como o Btrfs) | flexível, `/home` monta direto, menos código |
| B. Raiz primeiro | ordem obrigatória no boot, raiz sai por último, mais um estado para proteger |
| C. Só embaixo do raiz | tudo de B, e prende os caminhos |

**Recomendo A.** Exigir o raiz não protege nenhum dado; quem protege é a instância única.

Montar embaixo do raiz continua permitido: os subvolumes não aparecem como pastas (`docs/arquitetura.md:516`), então você cria um diretório comum e monta ali. Nesse caso, desmonta o filho antes do pai.

## 3. A mudança por dentro

```
hoje:      montagem = instância + subvolume

proposto:       INSTÂNCIA
               /    |    \
           raiz   home   logs   (montagens)
```

A primeira montagem cria a instância e recupera o journal. As seguintes **se juntam** a ela sem reabrir o disco (o NetBSD só permite uma abertura: `sys/miscfs/specfs/spec_vnops.c:803-808`). A última a sair desfaz tudo.

**Vai para a instância**

- Núcleo, discos, journal e lista de montagens.
- A **porta de operações**: o controle que espera as operações em andamento antes de trocar o modo (hoje por montagem, `core/vibefs_vfs.c:174-212`).
- O aviso de **descongelamento**, os fechamentos de arquivo adiados e o estado de falha.
- A **gravação atrasada**. Hoje ela aponta para a montagem que a criou (`os/netbsd/vibefs_wb.c:182`, `:280`, `:567`).
- A marca de "disco ocupado" de todos os discos.

**Fica em cada montagem:** subvolume, `ro`, `noatime`/`relatime`, grupos, arquivos abertos, identificador.

**Como reconhecer o mesmo sistema**

- Só se junta quem informar **o mesmo dispositivo**, ainda válido, com o rótulo relido conferindo. O identificador gravado no disco (UUID) não basta: uma cópia (`dd`, snapshot do storage) tem o mesmo.
- Cópia em outro dispositivo **nunca se junta** (ver decisão 2).
- Imagem em arquivo: o critério é o próprio arquivo.
- Instância em falha não aceita novas montagens ("desmonte todas"). Hoje, desmontar e montar de novo recupera; isso tem de continuar valendo.

**Entrar e sair**

- Estados "montando", "ativa" e "fechando", sob uma trava que cobre juntar, sair e trocar de modo.
- Quem vai se juntar reserva o seu lugar logo no começo.
- "Fechando" só acaba depois de fechar os discos e limpar as marcas.
- `subvol=` errado na segunda montagem não pode desfazer a instância (hoje o erro desfaz o núcleo, `core/vibefs_vfs.c:398-406`).

## 4. Etapas (NetBSD primeiro)

1. **Separar instância e montagem**, ainda permitindo só uma. Já inclui porta, descongelamento, fechamentos adiados e gravação atrasada. Teste: a suíte atual passa.
2. **Várias montagens no núcleo**: contadores, lista, sair em qualquer ordem, contagem de "em uso" por montagem (hoje é global, `core/vibefs_vfs.c:456`).
3. **Regras entre montagens**: tabela de montados; apagar e montar não podem se cruzar. Retomar remoções interrompidas depois de "ativa", com o subvolume ainda recusado.
4. **Sincronizar e congelar todas as montagens**, com a ordem das travas definida antes.
5. **Operações de disco** (aumentar, remover, trim) sobre a instância.
6. **Kernel NetBSD**: segunda montagem e marca de disco ocupado.
7. **Ferramentas e documentação.**
8. **Testes de queda, disco cheio e carga** antes de usar dados reais.

O usuário só alcança várias montagens na etapa 6.

## 5. Implicações e riscos

### Riscos, do mais grave ao menos

1. **Perda de dados ao remover ou mover disco.** As escritas são paradas por um único "gancho" (função registrada pelo kernel, `core/vibefs_mount.c:797-803`). Se ele parar só uma montagem, as outras gravam em blocos que estão sendo movidos.
2. **Travamento no descongelamento.** O aviso é um só e cada montagem o sobrescreve (`core/vibefs_vfs.c:413`; `core/vibefs_mount.c:962-967`). Se a última a registrar sair, o descongelamento chama memória já liberada.
3. **Marca de disco ocupado.** Há uma por disco, apontando para **uma** montagem. Um disco acrescentado pela montagem B fica marcado com B (`os/netbsd/vibefs_vfsops.c:973`). Se a dona sair, sobra um ponteiro morto, consultado nas escritas (`spec_vnops.c:1521`). Trocar o dono não é simples: o kernel exige zerar antes (`:579`), e há escrita que pode estar lendo o valor antigo. Ideia a validar: a instância segura a referência à montagem marcada até o fim.
4. **Snapshot incompleto.** O congelamento descarrega por aquele mesmo gancho, uma montagem só (`os/netbsd/vibefs_vfsops.c:392-417`).
5. **Troca de modo sem esperar os outros.** Um `mount -u ro` por A mudaria o núcleo com B ainda operando.
6. **Apagar contra montar.** A remoção atual só confere o subvolume da própria montagem (`core/vibefs_vfs.c:2281`). Conferir "não montado" e marcar "apagando" tem de ser um passo único, também para `subvol=` numérico.
7. **Impasse (travamento mútuo).** Congelar, disco cheio e excesso de dados pendentes fariam uma montagem mexer em arquivos de outra, que pode estar saindo. É preciso segurar cada montagem antes de percorrê-la, pular as que estão saindo e não esperar por ela com a trava da instância na mão.

Um ponto que **não** é problema no NetBSD: desmontar uma montagem enquanto um comando longo (apagar, aumentar, remover) roda por ela. O comando a mantém ocupada e o `umount` espera (`sys/kern/vfs_mount.c:347-364`, `:952-953`). Efeito colateral provável: outros `umount` da máquina também esperam. O núcleo, testado sem kernel, precisa de um contador próprio.

### O que cada operação faz

| Operação | Comportamento proposto |
|---|---|
| `sync` | Journal único; `sync` geral descarrega todas |
| Congelar | Para o **sistema inteiro**; pede e desfaz por qualquer montagem |
| Aumentar, remover disco, trim | Sistema inteiro, por qualquer montagem |
| `fsck` com reparo | Só com todas desmontadas |
| Apagar subvolume | "Ocupado" se montado em qualquer lugar |
| Disco cheio | Espaço comum, sem cotas. A nova tentativa descarrega todas (`vibefs_vnops.c:626-650`) |
| Muitos dados pendentes | Limite global; precisa descarregar todas (`vibefs_vnops.c:1755-1763`) |
| Snapshot pelo `fss` do NetBSD | Não suportar com várias montagens: ele só enxerga a montagem dona da marca (`sys/dev/fss.c:771`). Usar `vibefsctl freeze` |

### Modo e opções

- Primeira versão: todas as montagens no mesmo modo (`ro` ou `rw`). Trocar com mais de uma responde "ocupado".
- Do sistema inteiro: discos, `degraded`, `force`, cache, setor, `discard`. Pedido diferente na segunda montagem é recusado com mensagem, inclusive por `mount -u`.

### Erros e desmontagem

- Falha grave de disco ou journal deixa **todos** os subvolumes em somente leitura. Subvolumes separam arquivos, não falhas.
- "Perdi dados" é informado na montagem afetada e lembrado pela instância.
- Forçar a saída de uma montagem solta só ela e **não descongela** o sistema se houver outras.
- Com o sistema congelado, sair de uma montagem com dados pendentes responde "ocupado", mesmo forçado (senão ficaria esperando o descongelamento).
- Já uma montagem recém-feita, sem dados pendentes, tem de sair **sempre** com sucesso: se o diretório já era ponto de montagem, o NetBSD desfaz à força e entra em pânico se falhar (`sys/kern/vfs_mount.c:877-881`, `:920-922`).

### NFS, Linux e cluster

- **NFS**: o identificador de cada montagem depende da ordem de montagem (`vibefs_vfsops.c:737`), e os clientes podem receber "identificador vencido" após reboot. Um identificador fixo ajuda, mas se colidir um comando administrativo pode agir no sistema errado (`vibefs_vfsops.c:1219-1226`). Tratar como item separado, com checagem de colisão.
- **Linux (FUSE) e rump**: cada montagem é um programa separado, então continua um subvolume só. No Linux a recusa do segundo só está garantida para disco (`os/user/vibefs_user_dev.c:336-338`), não para imagem.
- **Cluster (fase 3)**: a instância vira o "participante" de cada máquina. A tabela de montados terá de ser compartilhada.

### Falhas que já parecem existir hoje

- **Cópia e original misturados.** Com vários discos, a busca pode juntar discos dos dois (`core/vibefs_ctl.c:287-297`), e o `mount_vibefs` não olha o aviso de duplicata (`os/netbsd/mount_vibefs/mount_vibefs.c:385-402`). A especificação diz que seria recusado (`docs/arquitetura.md:1248`).
- **`fsck` e `newfs`** reconhecem "montado" só pelo nome do primeiro disco (`tools/fsck/fsck_vibefs.c:70-93`).
- **Imagem em arquivo** não recebe a marca de ocupado (`vibefs_os_nb.c:777`, `:813`).

## 6. O formato em disco muda?

**Não.** A mudança é só no código.

## 7. Testes

Depois de cada um: `fsck_vibefs` e comparação do conteúdo.

- Duas e três montagens gravando juntas; desmontar em todas as ordens.
- Congelar e descongelar depois de cada saída, com dados pendentes e arquivos mapeados em memória; conferir a cópia.
- `umount` durante apagar, aumentar e remover.
- Aumentar por uma montagem e depois desmontar a dona da marca.
- Apagar e montar o mesmo subvolume em laço; montar durante a última desmontagem.
- `mount -u` junto com uma nova montagem; montar sobre diretório já montado; montar com o sistema congelado.
- Falha de disco com montagens ativas; disco cheio por um subvolume enquanto outro grava.
- Cópia do disco ao lado do original.
- Queda de energia no meio de tudo, com e sem journal.

Para testar no rump, as duas montagens precisam estar no mesmo processo.

## Ainda não verificado

- Se o kernel aceita manter a marca numa montagem já desmontada (risco 3).
- Se o impasse do risco 7 acontece de fato.
- Se o kernel já impede o `fsck` de gravar num segundo disco de um sistema montado.
- Se hoje dá mesmo para montar uma cópia ao lado do original com a lista de discos.
- Disco que some e outro reaparece com o mesmo número de dispositivo.
- O que o NetBSD faz ao forçar o pai com um filho montado.
- Montar durante um congelamento: entrar já parada ou recusar (sugiro recusar).

## 8. Decisões suas

| # | Decisão | Minha sugestão |
|---|---|---|
| 1 | Exigir o raiz montado ou montagem embaixo dele? | Não |
| 2 | Cópia do disco ao lado do original: recusar ou montar separada? | Montar separada, sem nunca juntar |
| 3 | Mesmo subvolume em dois lugares? | Recusar (o `nullfs` repete uma pasta montada) |
| 4 | Misturar `ro` e `rw` já na primeira versão? | Não |
| 5 | Opção do sistema conflitante? | Recusar |
| 6 | Identificador NFS fixo? | Sim, como item separado |
| 7 | Linux/FUSE com um subvolume só? | Sim, por enquanto |
| 8 | Cotas por subvolume? | Outro projeto |
| 9 | Corrigir antes a mistura de cópia e original? | Sim, confirmando com um teste |

Se estiver de acordo, o próximo passo é detalhar só a etapa 1.
