# Plano: ficar só com o raiz (retirar os subvolumes)

Apenas plano, feito em 25/12/2026 por leitura do código. Nada foi compilado nem alterado.

## É complicado?

**Não muito.** A maior parte do código de subvolumes está em blocos isolados, e o formato no disco não muda.

| O quê | Linhas, aproximadas |
|---|---|
| Código só de subvolume, que sai | 1.400 (de cerca de 38 mil no núcleo) |
| Testes que saem | 420 |
| Testes novos a escrever | 100 a 150 |
| Código misturado com o raiz, que fica | 350 a 450 |

O cuidado está em um ponto: o próprio raiz é o "subvolume 0" de uma tabela. Se a tabela continuar existindo, só com ele, o trabalho é quase todo apagar. Arrancar a tabela também não compensa.

## Três opções

| Opção | O que faz | Avaliação |
|---|---|---|
| A. Só fechar as portas | Recusa criar e montar subvolume; o código fica | Rápida e segura, mas deixa cerca de 900 linhas sem uso nem teste no kernel |
| **B. Apagar o código, manter o formato** | Sai o código; o disco continua igual | **Recomendada** |
| C. Tirar também do formato | Muda o que é gravado no disco | Não recomendada: muito trabalho e impede retomar sem reformatar |

## O que sai na opção B

- `core/vibefs_subvol.c` e `.h`.
- O comando `vibefsctl subvol` e os pedidos correspondentes ao kernel e ao programa do FUSE.
- A opção de montagem `subvol=`, que passa a ser recusada.
- A retomada de "apagar subvolume" na montagem.
- `tests/test_subvol.c` e os trechos de subvolume nos scripts.

## O que fica

- Os campos no disco (tabela de subvolumes, número do subvolume em cada inode), para retomar no futuro.
- A criação da tabela só com o raiz, no `newfs`.
- A conferência do `fsck` em todas as raízes da tabela. Se olhasse só o raiz, levaria os arquivos dos outros para `lost+found`.
- A movimentação da tabela quando um disco é removido.

## Discos que já tiveram subvolume

Eles têm uma marca gravada que **nunca é apagada**. Há duas políticas:

| Política | Efeito |
|---|---|
| **Somente leitura (recomendada)** | Sem risco de estragar o que há nos outros subvolumes. Esse disco não pode mais ser verificado com reparo, aumentado nem ter disco removido |
| Continuar gravável, mostrando só o raiz | Sem restrições, mas grava num disco com estruturas não mais testadas, e o espaço dos outros subvolumes fica preso |

Como só há discos de teste, reformatá-los resolve.

## Um defeito que já existe hoje

O `fsck_vibefs` **não confere essa marca**: ele pode aplicar o journal e consertar mapas num disco com um recurso que ele não conhece. Isso deve ser corrigido primeiro, com ou sem a retirada.

## Etapas

0. Marcar no git a versão com subvolumes (para retomar depois).
1. Corrigir o `fsck` e a mensagem de journal pendente.
2. Escrever o teste: um disco com um segundo subvolume povoado não pode ter nada movido nem apagado.
3. Fechar as portas (montagem, comandos).
4. Apagar o código do núcleo e rodar todos os testes.
5. Validar no NetBSD, com atenção à remoção de disco.
6. Atualizar a especificação e marcar o plano de múltiplas montagens como adiado.

## Cuidados

- A parte do FUSE só se testa no Linux, e os testes hoje estão só no NetBSD.
- Código apagado envelhece: quando for retomado, vai precisar de ajustes. Manter o desenho na especificação ajuda.

## Decisões suas

1. Opção A ou B?
2. Disco antigo: somente leitura ou continuar gravável?
