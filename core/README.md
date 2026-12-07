# core/

Núcleo portátil do Vibe FS em C11: formato no disco, árvores B+, alocador,
diretórios, inodes, cache de metadados e journal. Não chama o sistema
operacional diretamente; tudo passa pela interface da camada de SO.
