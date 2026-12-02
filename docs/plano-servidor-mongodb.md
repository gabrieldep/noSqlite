# Plano: noSqlite como servidor compatível com MongoDB

## Problema

Hoje o noSqlite é uma biblioteca embutida com CLI própria. O objetivo é adicionar um servidor TCP (`nosqlited`) que fale o protocolo do MongoDB, para que o MongoDB Compass e os drivers oficiais (como o .NET) usem o noSqlite no lugar de um mongod. A biblioteca embutida e a CLI continuam existindo, no estilo do SQLite.

## Requisitos

1. **Compatibilidade:** nível intermediário e fácil de expandir. Inclui handshake, administração, CRUD com filtros, cursores, índices e `aggregate` básico.
2. **Formato de dados:** BSON real como formato interno, no lugar do formato atual.
3. **Execução:** uso local, com possibilidade de rodar em servidor Linux ou Windows. Haverá uma camada de portabilidade para arquivos, sockets e threads. Serão threads por conexão com um lock global no engine.
4. **Bancos de dados:** um arquivo `.nosqlite` por banco, dentro de uma pasta de dados.
5. **Documentos grandes:** páginas de overflow entram neste plano, até 16 MB.
6. **Validação:** Compass e .NET SDK instalados. Testes automáticos em C com mensagens reais capturadas, mais validação manual com os dois.

## Contexto encontrado

- **Protocolo:** TCP na porta 27017, inteiros em little-endian, header de 16 bytes (`messageLength`, `requestID`, `responseTo`, `opCode`). Os drivers atuais usam só `OP_MSG` (2013), com seção de corpo em BSON (tipo 0) e seção de sequência de documentos (tipo 1, usada pelo `insert`).
- **Handshake legado:** o `hello`/`isMaster` inicial ainda pode chegar como `OP_QUERY` (2004) e exige resposta em `OP_REPLY` (opcode 1).
- **Opcionais:** o checksum CRC-32C e a compressão (`OP_COMPRESSED`) são opcionais. O servidor anuncia que não comprime.
- **BSON real:** os códigos dos tipos são diferentes dos atuais (double=1, string=2, documento=3, array=4, binary=5, ObjectId=7, bool=8, datetime=9, null=10, regex=11, int32=16, timestamp=17, int64=18, decimal128=19, minKey=-1, maxKey=127). O `_id` padrão dos drivers é ObjectId de 12 bytes e pode ser de qualquer tipo.
- **Código atual que muda:**
  - O índice primário só aceita UUID.
  - O catálogo cabe em uma página.
  - O limite de documento é 4080 bytes.
  - `page_manager` usa `long` para o offset, o que limita arquivos a 2 GB no Windows.
  - Não há lock de arquivo.
  - O buffer pool não é thread-safe.

Fontes: [MongoDB Wire Protocol](https://www.mongodb.com/docs/manual/reference/mongodb-wire-protocol/) e [BSON spec](https://bsonspec.org/spec.html).

## Solução proposta

```mermaid
flowchart TD
  C[Compass / driver .NET] -->|TCP 27017| N[net: sockets + threads]
  N --> W[wire: OP_MSG / OP_QUERY / OP_REPLY]
  W --> R[registro de comandos]
  R --> Q[query: filtros, update, aggregate, cursores]
  Q --> E[Environment: pasta de dados, bancos, coleções]
  E --> B[BSON real]
  E --> I[índices: _id + secundários em memória]
  E --> S[storage: slotted pages, overflow, free list]
  S --> P[buffer pool + page manager]
  CLI[CLI embutida] --> E
```

### Decisões de projeto

- **Extensibilidade:** comandos, operadores de filtro, operadores de update e estágios do aggregate ficam em tabelas (nome para função). Adicionar um item novo é escrever uma função e uma linha na tabela.
- **Chave do índice:** o `_id` vira uma chave genérica (bytes canônicos do valor BSON). Números são normalizados, porque `1`, `1L` e `1.0` são o mesmo `_id` no Mongo.
- **Formato de arquivo v2:** cada registro tem 1 byte de cabeçalho (inline ou stub de overflow). A versão sobe para 2 e arquivos v1 são rejeitados com mensagem clara. É uma quebra de compatibilidade aceita, por ser um projeto de aprendizado.
- **Versão anunciada:** servidor 6.0 (`maxWireVersion` 17), configurável. Não anunciamos `topologyVersion`, então os drivers fazem polling simples. Anunciamos `maxBsonObjectSize` 16777216 e `maxMessageSizeBytes` 48000000.
- **Sessões e transações:** `lsid`, `$clusterTime`, `readConcern` e `writeConcern` são aceitos e ignorados. Uma transação (`startTransaction`) devolve o mesmo erro de um mongod standalone (código 20).
- **Concorrência:** uma thread por conexão e um mutex global por comando. O engine continua sem locks internos.
- **Segurança:** sem autenticação, o servidor escuta em `127.0.0.1` por padrão e avisa no log se for configurado `0.0.0.0`. Nomes de banco são validados (sem `/ \ . " $ * < > : | ?`, até 63 caracteres, sem nomes reservados do Windows, sem diferir só por maiúsculas) para evitar acesso fora da pasta de dados.

### Fora do escopo (pontos de expansão)

Autenticação SCRAM, TLS, transações, change streams, replica set, `$lookup`, `$facet`, índices de texto e geográficos, TTL, collations, `explain`, WAL.

### Riscos

- O Compass usa muitos comandos além dos documentados. Por isso o servidor terá modo de log de comandos e dump hexadecimal do wire, para descobrir o que falta de forma iterativa.
- O LINQ do .NET pode gerar pipelines com expressões fora do subconjunto implementado.
- Sem WAL, uma queda durante uma escrita pode corromper o banco. É o maior risco para uso em servidor, e recomendo tratar depois.

## Divisão em tarefas

### Fase A: base

**Task 1: Camada de portabilidade de arquivo, lock e mutex**
- Objetivo: tornar o armazenamento seguro para arquivos grandes e para uso por um processo só.
- Implementação:
  - Criar `src/platform/` com offset de 64 bits (`fseeko`/`_fseeki64`), `fsync`, lock exclusivo do arquivo (`flock`/`LockFileEx`) e mutex.
  - Ajustar `page_manager` para usar essa camada.
  - Adicionar o alvo `make windows`, que cross-compila com `mingw-w64` no WSL.
- Testes: abrir o mesmo arquivo duas vezes devolve erro claro, o offset de página usa 64 bits, e o lock é liberado ao fechar.
- Demo: duas instâncias da CLI no mesmo `.nosqlite`, e a segunda recusa com mensagem. `make windows` gera um `.exe`.

**Task 2: BSON real (`src/bson/`)**
- Objetivo: ler, escrever e comparar BSON completo.
- Implementação:
  - Todos os tipos da especificação, incluindo subdocumentos, arrays, ObjectId, datetime, binary (subtipo 4 para UUID), regex, timestamp, decimal128 (guardado como 16 bytes opacos), minKey e maxKey.
  - Builder aninhado, leitor e validador com limite de profundidade (100) e de tamanho (16 MB).
  - Busca por caminho com pontos (`a.b.c`).
  - Comparação segundo a ordem de tipos do Mongo, com números `int32`/`int64`/`double` comparados entre si.
  - Geração de ObjectId (timestamp, 5 bytes aleatórios, contador).
- Testes: round-trip de cada tipo, ordem de comparação, buffers truncados e malformados, profundidade excessiva.
- Demo: um teste monta `{_id: ObjectId, tags: ["a","b"], dono: {nome: "ana"}}`, valida e lê de volta.

**Task 3: Extended JSON relaxado**
- Objetivo: converter entre texto JSON e BSON, para a CLI e para escrever testes de forma legível.
- Implementação: parser e printer com `$oid`, `$date`, `$numberLong`, `$numberDouble` e `$binary`/`$uuid`. Erros com linha e coluna.
- Testes: round-trip de documentos aninhados, escapes e Unicode, entradas inválidas.
- Demo: a função converte `{"nome":"ana","idade":30,"tags":["x"]}` em BSON e imprime o mesmo texto.

**Task 4: Migrar o engine para BSON e ObjectId**
- Objetivo: substituir `core/document` pelo BSON real em toda a API.
- Implementação:
  - `collection_insert` recebe BSON e gera ObjectId quando falta `_id`.
  - O índice primário passa a usar chave canônica do `_id`.
  - O registro ganha o byte de cabeçalho do formato v2.
  - A CLI aceita JSON: `insert users {"nome":"ana"}`.
  - Remover `document.*`, mantendo apenas o que o BSON novo reaproveita do UUID.
- Testes: reescrever os testes de documento e de banco para BSON, incluindo `_id` de tipos diferentes e a normalização numérica, e rejeitar arquivo v1.
- Demo: a CLI insere e busca um documento com arrays e subdocumentos, e ele persiste ao reabrir.

**Task 5: Páginas de overflow (até 16 MB)**
- Objetivo: aceitar documentos maiores que uma página.
- Implementação:
  - Um tipo de página `OVERFLOW` encadeada, com um stub no slot (tamanho total e primeira página).
  - Leitura e escrita passam pelo buffer pool sem manter páginas fixadas por muito tempo.
  - A exclusão libera a cadeia inteira para a free list.
  - Erro `DOC_TOO_LARGE` acima de 16 MB.
- Testes: documentos de 5 KB, 1 MB e 16 MB, exclusão que devolve páginas, reinserção que reaproveita o espaço, e persistência.
- Demo: inserir um documento de 2 MB e lê-lo de volta.

**Task 6: Ambiente multi-banco e catálogo em cadeia**
- Objetivo: trabalhar com vários bancos, cada um em um arquivo.
- Implementação:
  - `Environment` com pasta de dados, abertura preguiçosa de `<banco>.nosqlite`, listagem por varredura da pasta e `drop_database` apagando o arquivo.
  - Catálogo em cadeia de páginas com registros BSON (nome, id, primeira página, índices). Isso remove o limite de cerca de 100 coleções.
  - `drop_collection`, validação dos nomes e mutex global exposto (`env_lock`/`env_unlock`).
- Testes: criar e apagar bancos e coleções, nomes inválidos (incluindo `..` e separadores), 500 coleções, persistência.
- Demo: na CLI, `use loja`, `show dbs`, `show collections` e `drop`.

### Fase B: motor de consultas

**Task 7: Filtros e `find` com skip e limit**
- Objetivo: consultar por campos.
- Implementação: matcher com `$eq $ne $gt $gte $lt $lte $in $nin $and $or $nor $not $exists $type $size $all $elemMatch`, caminhos com pontos e semântica de arrays. A tabela de operadores é extensível. `collection_find(filtro, opções)` devolve um iterador.
- Testes: tabela de casos de filtro, incluindo comparação entre tipos diferentes e campos dentro de arrays.
- Demo: `find users {"idade":{"$gt":25}}` na CLI.

**Task 8: Sort e projection**
- Objetivo: ordenar e escolher campos.
- Implementação: ordenação multi-campo pela ordem BSON, projeção por inclusão e exclusão (com tratamento de `_id`) e subdocumentos.
- Testes: ordenação mista, estabilidade, projeção aninhada, erro ao misturar inclusão e exclusão.
- Demo: `find users {} sort {"idade":-1} project {"nome":1}`.

**Task 9: Update, delete em massa, count, distinct e findAndModify**
- Objetivo: alterar documentos.
- Implementação: operadores `$set $unset $inc $mul $min $max $rename $push $pull $addToSet $pop $currentDate`, documento de substituição, `upsert`, `multi`, `delete` com limite, `count`, `distinct`, `findAndModify`. Resultados com `n`, `nModified` e `upserted`.
- Testes: cada operador, `_id` imutável, atualização que muda o tamanho (inline para overflow e de volta), índices consistentes depois.
- Demo: `update users {"nome":"ana"} {"$inc":{"idade":1}}` e depois `find`.

**Task 10: Índices secundários**
- Objetivo: acelerar buscas e garantir unicidade.
- Implementação: `createIndex`, `dropIndex` e `listIndexes`, com definição persistida no catálogo. A estrutura é um índice ordenado em memória (simples e composto, com opção `unique`), reconstruído ao abrir. O planejador usa o índice para igualdade, faixa e ordenação no primeiro campo. Violação de unicidade devolve duplicate key (11000).
- Testes: unicidade, índice usado (contador de documentos examinados), consistência após update e delete, e reabertura.
- Demo: com 100 mil documentos, uma busca com índice examina 1 documento contra 100 mil sem ele.

**Task 11: Pipeline de aggregation**
- Objetivo: suportar o `aggregate` usado por Compass e drivers.
- Implementação: estágios `$match $sort $limit $skip $project $group $count $unwind $addFields $sample $collStats`. Expressões básicas (`$field`, literais, `$add $subtract $multiply $divide $concat $cond $ifNull`) e acumuladores `$sum $avg $min $max $first $last $push $addToSet`. Tabelas de estágios e de expressões extensíveis.
- Testes: um conjunto de pipelines com resultado esperado, e erro claro para estágio não suportado.
- Demo: na CLI, agrupar vendas por categoria somando o total.

**Task 12: `$regex` com motor próprio**
- Objetivo: busca por texto sem depender de `regex.h` (que não existe no Windows).
- Implementação: matcher mínimo (literais, `.`, `* + ?`, `^ $`, classes, alternância e grupos simples, opção `i`).
- Testes: casos de regex, entradas patológicas com limite de passos.
- Demo: `find users {"nome":{"$regex":"^an"}}`.

### Fase C: rede

**Task 13: Servidor TCP (`nosqlited`)**
- Objetivo: aceitar conexões e ler mensagens com segurança.
- Implementação:
  - Sockets e threads portáveis (POSIX e Winsock). Uma thread por conexão, com limite de conexões.
  - Leitura do header e validação do tamanho (16 a 48 000 000 bytes).
  - Opções `--port`, `--bind`, `--data`, `--log-wire` (dump hexadecimal) e `--log-commands`.
  - Desligamento limpo no Ctrl+C.
- Testes: um cliente de teste em C conecta em porta efêmera, envia mensagens e valida tamanhos inválidos e conexões que caem.
- Demo: `nosqlited --port 27017` aceita a conexão do Compass e registra o dump da mensagem inicial.

**Task 14: Protocolo wire e handshake**
- Objetivo: entender o que os drivers enviam e responder ao handshake.
- Implementação:
  - Parser e serializador de `OP_MSG` (seções 0 e 1, `checksumPresent`, `moreToCome`) e de `OP_QUERY` com resposta `OP_REPLY`.
  - Registro de comandos (nome para função) com os comandos `hello`, `isMaster`, `ping`, `buildInfo`, `whatsmyuri` e `endSessions`.
  - Respostas de erro no formato do Mongo (`ok:0`, `errmsg`, `code`, `codeName`; 59 para comando desconhecido).
  - Capturar o tráfego do Compass e do .NET com `--log-wire` e salvar como fixtures em `tests/fixtures/`.
- Testes: replay dos fixtures capturados, mensagens malformadas fecham a conexão sem derrubar o servidor.
- Demo: o driver .NET abre a conexão e executa um `ping` com sucesso.

**Task 15: Comandos de administração e metadados**
- Objetivo: o Compass conectar e mostrar a árvore de bancos e coleções.
- Implementação: `listDatabases`, `listCollections`, `create`, `drop`, `dropDatabase`, `collStats`, `dbStats`, `hostInfo`, `getCmdLineOpts`, `connectionStatus`, `getParameter`, `serverStatus` mínimo. Comandos que não existem num standalone ou que o Compass tolera falhar (como `atlasVersion`) respondem com o erro certo.
- Testes: resposta de cada comando contra fixtures.
- Demo: o Compass conecta a `mongodb://localhost:27017` e exibe a lista de bancos e coleções.

**Task 16: Comandos de dados e cursores**
- Objetivo: CRUD completo pelos clientes.
- Implementação: `insert` (ordenado e não ordenado, `writeErrors` com 11000), `find` com `firstBatch` (101 por padrão), `getMore`, `killCursors`, `update`, `delete`, `count`, `distinct` e `findAndModify`. Cursor guarda um snapshot dos ids, tem timeout por inatividade e id de 64 bits diferente de zero.
- Testes: lotes grandes com `getMore`, cursor expirado (43), escrita parcial em lote com erros.
- Demo: no Compass, ver, inserir, editar e apagar documentos. No .NET, rodar um CRUD com `InsertOne`, `Find`, `UpdateOne` e `DeleteOne`.

**Task 17: Índices e aggregate pela rede**
- Objetivo: as abas de índices, schema e aggregations do Compass funcionarem.
- Implementação: comandos `createIndexes`, `listIndexes`, `dropIndexes` e `aggregate` com cursor, usando as tarefas 10 e 11.
- Testes: pipelines de fixtures do Compass (`$sample`, `$collStats`, `$group` de contagem).
- Demo: no Compass, criar um índice, abrir a aba Schema e rodar uma agregação.

**Task 18: Compatibilidade e robustez**
- Objetivo: tolerar o que os clientes enviam e sobreviver a entradas hostis.
- Implementação: ignorar com segurança `lsid`, `$readPreference`, `$clusterTime`, `txnNumber`, `readConcern` e `writeConcern`. Responder com erro padrão a transações e a `saslStart`. Timeout de conexões ociosas, limite de cursores e de conexões. Aviso quando o bind não é local. Fuzzing do parser (mutação dos fixtures) rodando com AddressSanitizer.
- Testes: mutação aleatória dos fixtures sem crash, vazamento ou leitura fora dos limites.
- Demo: rodar o fuzzer por alguns minutos sem falhas.

**Task 19: Validação com .NET, Compass e Windows**
- Objetivo: confirmar o uso real.
- Implementação: projeto de console em `tests/e2e/dotnet/` com `MongoDB.Driver` (CRUD com classes, filtros LINQ, índice, aggregation). Roteiro manual do Compass em `docs/compass-checklist.md`. Rodar o `nosqlited.exe` gerado por `make windows` direto no Windows.
- Testes: o projeto .NET termina com código 0 contra o servidor. O roteiro do Compass é conferido item a item.
- Demo: `dotnet run` contra `nosqlited`, e o Compass navegando nos mesmos dados.

**Task 20: Documentação**
- Objetivo: deixar o projeto utilizável por terceiros.
- Implementação: atualizar o README (como iniciar o servidor e conectar, opções, tabela de comandos e operadores suportados, limites, aviso de segurança sobre falta de autenticação) e `docs/compatibilidade.md`. Atualizar o `project.md` com a nova arquitetura.
- Demo: alguém novo segue o README, sobe o servidor e conecta o Compass.

## Recomendação após o plano

Um WAL/journal para crash safety. Ele fica fora deste plano, mas é o item mais importante antes de usar em servidor.
