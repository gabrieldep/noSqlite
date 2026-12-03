# Notas de implementação (rascunho de trabalho)

Ambiente: WSL Ubuntu 26.04, gcc 15.2, make, Criterion 2.4.1, ASan. Sem sudo (mingw-w64 não instalado).
Windows: .NET SDK 10.0.404, Compass 1.53.4 em %LOCALAPPDATA%\MongoDBCompass.

## Módulos

- `src/platform/` arquivo (FILE* sem buffer, `fseeko`/`_fseeki64`, `flock`/`LockFileEx` num byte alto),
  fsync, mutex, threads, sockets, tempo, random, diretórios.
- `src/core/util/buf.h` buffer de bytes crescente.
- `src/errors/` códigos NOSQLITE_* + `NsError {code (Mongo), msg}`.
- `src/bson/` tipos reais, iterador com checagem de limites, builder aninhado (chave automática em arrays),
  validação (profundidade 100, tamanho), caminho com pontos, comparação na ordem do Mongo,
  chave canônica (hash/igualdade, números normalizados), ObjectId, decimal128 (texto e double).
- `src/bson/json.c` Extended JSON relaxado e canônico. Objetos especiais são detectados depois de
  montados como subdocumento e substituídos no builder.
- `src/core/storage/heap.c` registros em cadeia de slotted pages, byte de cabeçalho
  (0 = inline, 1 = stub de overflow: u32 tamanho, u32 primeira página), páginas OVERFLOW encadeadas.
  Usado pelo catálogo e pelas coleções.
- `src/api/database.c` um arquivo por banco, catálogo em cadeia com registros BSON.
- `src/api/env.c` pasta de dados, abertura preguiçosa, mutex global.
- `src/core/index/` primário (hash da chave canônica do `_id`) e secundário (skip list ordenada em memória).
- `src/query/` matcher, regex, sort, projection, update (árvore mutável), expr, aggregate (modelo push), query.c.
- `src/server/` wire (OP_MSG, OP_QUERY, OP_REPLY), registro de comandos, cursores globais, servidor.
- `apps/server/main.c` (`nosqlited`).

## Progresso

- [x] Task 1 plataforma, lock, `make windows` (toolchain mingw extraído em ~/.local/opt/mingw-w64 via apt-get download).
- [x] Task 2 BSON (12 testes, ASan limpo).
- [x] Task 3 Extended JSON (11 testes, ASan limpo).
- [x] Tasks 4-6 storage: heap com registros v2 + overflow, catálogo em cadeia, Environment, CLI JSON
      (database 16, overflow 5, env 6, cli 5 testes; suíte inteira limpa no ASan).
- [x] Tasks 7-10, 12: regex (7), matcher (6 tabelas ~150 casos), find/sort/projection (7), update (11),
      índices (10, inclui demo 100k: 100000 vs 1 examinados). ASan limpo.
- [x] Task 11 aggregate (7 testes), CLI de consultas (find/update/delete/distinct/aggregate/índices).
      Suíte inteira (22 binários) limpa no ASan; build Windows sem avisos (macro NS_FORMAT_PRINTF).
- [ ] Fase C: net, wire, comandos, cursores, nosqlited.

Scripts de apoio (não versionados): build/tmp/t.sh <filtro>, build/tmp/asan.sh <filtro>, build/tmp/build_all.sh.

## Decisões

- Formato v2: versão 2 no cabeçalho; v1 recusado com `NOSQLITE_ERR_UNSUPPORTED_VERSION`.
- Cursor de `find` guarda chaves canônicas dos `_id`; cursor de `aggregate` guarda documentos.
- Planejador: `_id` por igualdade usa o índice primário; secundário para igualdade, `$in`, faixa e
  ordenação quando o sort é prefixo do índice e o índice não é multikey.
- Servidor: uma thread por conexão, mutex global por comando; flush das páginas sujas após cada escrita.
- Timeout ocioso desligado por padrão (pools dos drivers ficam ociosos); timeout de mensagem parcial 30 s.
