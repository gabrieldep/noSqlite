#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/database.h"
#include "bson/json.h"
#include "query/aggregate.h"

static const char *TEST_DB = "test_aggregate.nosqlite";
static Database *db;
static Collection *vendas;

static BsonDoc parse_any(const char *json)
{
    BsonDoc d = {0};
    bool is_array;
    JsonError err;
    cr_assert_eq(json_to_bson_any(json, strlen(json), &d, &is_array, &err), NOSQLITE_OK, "%s: %s", json, err.message);
    return d;
}

static void setup(void)
{
    remove(TEST_DB);
    cr_assert_eq(db_open(TEST_DB, &db), NOSQLITE_OK);
    cr_assert_eq(db_create_collection(db, "vendas", &vendas, NULL), NOSQLITE_OK);
    const char *docs[] = {
        "{\"_id\":1,\"cat\":\"livro\",\"total\":10,\"itens\":[\"a\",\"b\"],\"cliente\":{\"nome\":\"ana\"},\"qtd\":1}",
        "{\"_id\":2,\"cat\":\"livro\",\"total\":15.5,\"itens\":[],\"cliente\":{\"nome\":\"bob\"},\"qtd\":2}",
        "{\"_id\":3,\"cat\":\"jogo\",\"total\":40,\"itens\":[\"c\"],\"cliente\":{\"nome\":\"ana\"},\"qtd\":1}",
        "{\"_id\":4,\"cat\":\"jogo\",\"total\":20,\"cliente\":{\"nome\":\"caio\"},\"qtd\":3}",
        "{\"_id\":5,\"cat\":\"musica\",\"total\":5,\"itens\":null,\"qtd\":1}",
    };
    for (size_t i = 0; i < 5; i++) {
        BsonDoc d = parse_any(docs[i]);
        cr_assert_eq(collection_insert(vendas, d.data, d.len, NULL, NULL), NOSQLITE_OK);
        bson_doc_free(&d);
    }
}

static void teardown(void)
{
    db_close(db);
    remove(TEST_DB);
}

TestSuite(aggregate, .init = setup, .fini = teardown);

/* Runs a pipeline and returns the results as a JSON array. */
static char *run(Collection *c, const char *pipeline)
{
    BsonDoc p = parse_any(pipeline);
    DocList out = {0};
    NsError err;
    ns_error_clear(&err);
    AggOptions opts = {.host = "testhost:27017"};
    int rc = aggregate_run(c, p.data, p.len, &opts, &out, &err);
    cr_assert_eq(rc, NOSQLITE_OK, "%s: %s", pipeline, err.msg);
    Buf b;
    buf_init(&b);
    buf_putc(&b, '[');
    for (size_t i = 0; i < out.n; i++) {
        if (i > 0) buf_putc(&b, ',');
        bson_to_json(&b, out.docs[i].data, out.docs[i].len, JSON_RELAXED);
    }
    buf_putc(&b, ']');
    doclist_free(&out);
    bson_doc_free(&p);
    buf_cstr(&b);
    return (char *)buf_detach(&b, NULL);
}

static void expect(const char *pipeline, const char *expected)
{
    char *got = run(vendas, pipeline);
    cr_assert_str_eq(got, expected, "pipeline %s", pipeline);
    free(got);
}

static void expect_error(const char *pipeline, int code, const char *fragment)
{
    BsonDoc p = parse_any(pipeline);
    DocList out = {0};
    NsError err;
    ns_error_clear(&err);
    cr_assert_neq(aggregate_run(vendas, p.data, p.len, NULL, &out, &err), NOSQLITE_OK, "accepted %s", pipeline);
    cr_assert_eq(err.code, code, "%s: %d %s", pipeline, err.code, err.msg);
    cr_assert_not_null(strstr(err.msg, fragment), "%s: %s", pipeline, err.msg);
    doclist_free(&out);
    bson_doc_free(&p);
}

Test(aggregate, group_by_category_summing_totals)
{
    expect("[{\"$group\":{\"_id\":\"$cat\",\"soma\":{\"$sum\":\"$total\"}}},{\"$sort\":{\"_id\":1}}]",
           "[{\"_id\":\"jogo\",\"soma\":60},{\"_id\":\"livro\",\"soma\":25.5},{\"_id\":\"musica\",\"soma\":5}]");
    expect("[{\"$match\":{\"total\":{\"$gt\":10}}},{\"$group\":{\"_id\":\"$cat\",\"total\":{\"$sum\":\"$total\"}}},"
           "{\"$sort\":{\"total\":-1}}]",
           "[{\"_id\":\"jogo\",\"total\":60},{\"_id\":\"livro\",\"total\":15.5}]");
}

Test(aggregate, accumulators)
{
    expect("[{\"$group\":{\"_id\":null,\"media\":{\"$avg\":\"$qtd\"},\"max\":{\"$max\":\"$total\"},"
           "\"min\":{\"$min\":\"$total\"},\"primeiro\":{\"$first\":\"$_id\"},\"ultimo\":{\"$last\":\"$_id\"},"
           "\"todos\":{\"$push\":\"$cat\"},\"cats\":{\"$addToSet\":\"$cat\"},\"n\":{\"$count\":{}},\"um\":{\"$sum\":1}}}]",
           "[{\"_id\":null,\"media\":1.6,\"max\":40,\"min\":5,\"primeiro\":1,\"ultimo\":5,"
           "\"todos\":[\"livro\",\"livro\",\"jogo\",\"jogo\",\"musica\"],\"cats\":[\"livro\",\"jogo\",\"musica\"],"
           "\"n\":5,\"um\":5}]");
    expect("[{\"$group\":{\"_id\":\"$cliente.nome\",\"n\":{\"$sum\":1}}},{\"$sort\":{\"n\":-1,\"_id\":1}}]",
           "[{\"_id\":\"ana\",\"n\":2},{\"_id\":null,\"n\":1},{\"_id\":\"bob\",\"n\":1},{\"_id\":\"caio\",\"n\":1}]");
    expect("[{\"$group\":{\"_id\":{\"c\":\"$cat\",\"q\":\"$qtd\"},\"n\":{\"$sum\":1}}},{\"$match\":{\"_id.c\":\"jogo\"}},"
           "{\"$sort\":{\"_id.q\":1}}]",
           "[{\"_id\":{\"c\":\"jogo\",\"q\":1},\"n\":1},{\"_id\":{\"c\":\"jogo\",\"q\":3},\"n\":1}]");
    expect("[{\"$sortByCount\":\"$cat\"}]",
           "[{\"_id\":\"livro\",\"count\":2},{\"_id\":\"jogo\",\"count\":2},{\"_id\":\"musica\",\"count\":1}]");
}

Test(aggregate, match_sort_skip_limit_count_project)
{
    expect("[{\"$match\":{\"cat\":\"livro\"}},{\"$count\":\"n\"}]", "[{\"n\":2}]");
    expect("[{\"$match\":{\"cat\":\"nada\"}},{\"$count\":\"n\"}]", "[]");
    expect("[{\"$sort\":{\"total\":-1}},{\"$limit\":2},{\"$project\":{\"_id\":0,\"total\":1}}]",
           "[{\"total\":40},{\"total\":20}]");
    expect("[{\"$skip\":3},{\"$project\":{\"_id\":1}}]", "[{\"_id\":4},{\"_id\":5}]");
    expect("[{\"$limit\":2},{\"$sort\":{\"_id\":-1}},{\"$project\":{\"_id\":1}}]", "[{\"_id\":2},{\"_id\":1}]");
    expect("[{\"$unset\":[\"itens\",\"cliente\"]},{\"$match\":{\"_id\":2}}]",
           "[{\"_id\":2,\"cat\":\"livro\",\"total\":15.5,\"qtd\":2}]");
    char *all = run(vendas, "[]");
    cr_assert_not_null(strstr(all, "\"_id\":5"));
    free(all);
}

Test(aggregate, unwind)
{
    expect("[{\"$unwind\":\"$itens\"},{\"$project\":{\"itens\":1}}]",
           "[{\"_id\":1,\"itens\":\"a\"},{\"_id\":1,\"itens\":\"b\"},{\"_id\":3,\"itens\":\"c\"}]");
    expect("[{\"$unwind\":{\"path\":\"$itens\",\"includeArrayIndex\":\"i\",\"preserveNullAndEmptyArrays\":true}},"
           "{\"$project\":{\"itens\":1,\"i\":1}}]",
           "[{\"_id\":1,\"itens\":\"a\",\"i\":0},{\"_id\":1,\"itens\":\"b\",\"i\":1},{\"_id\":2,\"i\":null},"
           "{\"_id\":3,\"itens\":\"c\",\"i\":0},{\"_id\":4,\"i\":null},{\"_id\":5,\"itens\":null,\"i\":null}]");
}

Test(aggregate, expressions_add_fields_and_replace_root)
{
    expect("[{\"$addFields\":{\"dobro\":{\"$multiply\":[\"$total\",2]},\"nome\":\"$cliente.nome\"}},"
           "{\"$match\":{\"_id\":1}},{\"$project\":{\"dobro\":1,\"nome\":1}}]",
           "[{\"_id\":1,\"dobro\":20,\"nome\":\"ana\"}]");
    expect("[{\"$project\":{\"cat\":1,\"caro\":{\"$cond\":[{\"$gte\":[\"$total\",20]},\"sim\",\"nao\"]},"
           "\"rotulo\":{\"$concat\":[\"$cat\",\"-\",{\"$toUpper\":\"$cat\"}]}}},{\"$limit\":1}]",
           "[{\"_id\":1,\"cat\":\"livro\",\"caro\":\"nao\",\"rotulo\":\"livro-LIVRO\"}]");
    expect("[{\"$project\":{\"x\":{\"$ifNull\":[\"$itens\",\"vazio\"]}}},{\"$match\":{\"_id\":{\"$in\":[4,5]}}}]",
           "[{\"_id\":4,\"x\":\"vazio\"},{\"_id\":5,\"x\":\"vazio\"}]");
    expect("[{\"$match\":{\"cliente\":{\"$exists\":true}}},{\"$replaceWith\":\"$cliente\"}]",
           "[{\"nome\":\"ana\"},{\"nome\":\"bob\"},{\"nome\":\"ana\"},{\"nome\":\"caio\"}]");
    expect("[{\"$match\":{\"_id\":3}},{\"$replaceRoot\":{\"newRoot\":{\"id\":\"$_id\",\"n\":{\"$size\":\"$itens\"},"
           "\"ok\":{\"$and\":[true,{\"$in\":[\"c\",\"$itens\"]}]},\"t\":{\"$type\":\"$total\"},"
           "\"e\":{\"$arrayElemAt\":[\"$itens\",-1]},\"s\":{\"$subtract\":[\"$total\",{\"$abs\":-2}]},"
           "\"d\":{\"$divide\":[\"$total\",8]},\"m\":{\"$mod\":[\"$total\",7]},\"l\":{\"$literal\":\"$x\"}}}}]",
           "[{\"id\":3,\"n\":1,\"ok\":true,\"t\":\"int\",\"e\":\"c\",\"s\":38,\"d\":5.0,\"m\":5,\"l\":\"$x\"}]");
}

Test(aggregate, sample_and_stats)
{
    char *got = run(vendas, "[{\"$sample\":{\"size\":2}},{\"$project\":{\"_id\":1}}]");
    int a = 0, b = 0;
    cr_assert_eq(sscanf(got, "[{\"_id\":%d},{\"_id\":%d}]", &a, &b), 2, "%s", got);
    cr_assert_neq(a, b);
    free(got);
    got = run(vendas, "[{\"$sample\":{\"size\":10}},{\"$count\":\"n\"}]");
    cr_assert_str_eq(got, "[{\"n\":5}]");
    free(got);

    got = run(vendas, "[{\"$collStats\":{\"storageStats\":{},\"count\":{}}}]");
    cr_assert_not_null(strstr(got, "\"ns\":\"test_aggregate.vendas\""), "%s", got);
    cr_assert_not_null(strstr(got, "\"host\":\"testhost:27017\""));
    cr_assert_not_null(strstr(got, "\"storageStats\":{\"size\":"));
    cr_assert_not_null(strstr(got, "\"count\":5,"));
    cr_assert_not_null(strstr(got, "\"nindexes\":1"));
    free(got);
    got = run(vendas, "[{\"$indexStats\":{}}]");
    cr_assert_not_null(strstr(got, "\"name\":\"_id_\",\"key\":{\"_id\":1}"), "%s", got);
    free(got);

    /* A missing collection yields no documents. */
    got = run(NULL, "[{\"$match\":{}},{\"$count\":\"n\"}]");
    cr_assert_str_eq(got, "[]");
    free(got);
}

Test(aggregate, invalid_pipelines)
{
    expect_error("[{\"$lookup\":{}}]", MONGO_UNRECOGNIZED_PIPELINE_STAGE, "$lookup is not supported");
    expect_error("[{\"$foo\":1}]", MONGO_UNRECOGNIZED_PIPELINE_STAGE, "Unrecognized pipeline stage name: '$foo'");
    expect_error("[{\"$match\":{},\"$limit\":1}]", 40323, "exactly one field");
    expect_error("[{\"$limit\":0}]", 15958, "positive");
    expect_error("[{\"$group\":{\"total\":{\"$sum\":1}}}]", 15955, "must include an _id");
    expect_error("[{\"$group\":{\"_id\":1,\"x\":{\"$bogus\":1}}}]", 15952, "unknown group operator");
    expect_error("[{\"$project\":{\"a\":{\"$bogus\":1}}}]", 168, "Unrecognized expression");
    expect_error("[{\"$limit\":1},{\"$collStats\":{}}]", 40602, "first stage");
    expect_error("[{\"$sort\":{}}]", 15976, "at least one sort key");
    expect_error("[{\"$project\":{\"x\":{\"$divide\":[1,0]}}}]", 16608, "divide by zero");
    expect_error("[{\"$replaceWith\":\"$cliente\"}]", 40228, "must evaluate to an object");
    expect_error("[{\"$unwind\":\"itens\"}]", 28818, "prefixed with a '$'");
}

Test(aggregate, conversion_and_document_expressions)
{
    expect("[{\"$match\":{\"_id\":2}},{\"$project\":{\"_id\":0,\"d\":{\"$toDouble\":\"$qtd\"},\"i\":{\"$toInt\":\"$total\"},"
           "\"l\":{\"$toLong\":\"7\"},\"s\":{\"$toString\":\"$total\"},\"b\":{\"$toBool\":0},\"n\":{\"$toDouble\":\"$nada\"},"
           "\"t\":{\"$type\":{\"$toDouble\":\"$qtd\"}}}}]",
           "[{\"d\":2.0,\"i\":15,\"l\":7,\"s\":\"15.5\",\"b\":false,\"n\":null,\"t\":\"double\"}]");
    expect("[{\"$match\":{\"_id\":1}},{\"$project\":{\"_id\":0,\"kv\":{\"$objectToArray\":\"$cliente\"},"
           "\"back\":{\"$arrayToObject\":[[[\"x\",1],[\"y\",2]]]},\"size\":{\"$bsonSize\":\"$cliente\"}}}]",
           "[{\"kv\":[{\"k\":\"nome\",\"v\":\"ana\"}],\"back\":{\"x\":1,\"y\":2},\"size\":19}]");
    expect_error("[{\"$project\":{\"x\":{\"$toInt\":\"abc\"}}}]", 241, "Failed to parse number");
    expect_error("[{\"$project\":{\"x\":{\"$objectToArray\":\"$total\"}}}]", 40390, "requires a document input");
    expect_error("[{\"$project\":{\"x\":{\"$bsonSize\":\"$cat\"}}}]", 31393, "requires a document input");
}

/* The pipeline MongoDB Compass 1.53 runs to fill a collection's header. */
Test(aggregate, compass_collection_stats_pipeline)
{
    char *got = run(vendas,
        "[{\"$collStats\":{\"storageStats\":{}}},{\"$group\":{\"_id\":null,\"capped\":{\"$first\":\"$storageStats.capped\"},"
        "\"count\":{\"$sum\":\"$storageStats.count\"},\"size\":{\"$sum\":{\"$toDouble\":\"$storageStats.size\"}},"
        "\"storageSize\":{\"$sum\":{\"$toDouble\":\"$storageStats.storageSize\"}},"
        "\"totalIndexSize\":{\"$sum\":{\"$toDouble\":\"$storageStats.totalIndexSize\"}},"
        "\"freeStorageSize\":{\"$sum\":{\"$toDouble\":\"$storageStats.freeStorageSize\"}},"
        "\"unscaledCollSize\":{\"$sum\":{\"$multiply\":[{\"$toDouble\":\"$storageStats.avgObjSize\"},{\"$toDouble\":\"$storageStats.count\"}]}},"
        "\"nindexes\":{\"$max\":\"$storageStats.nindexes\"},\"storageSizeType\":{\"$first\":{\"$type\":\"$storageStats.storageSize\"}},"
        "\"freeStorageSizeType\":{\"$first\":{\"$type\":\"$storageStats.freeStorageSize\"}}}},"
        "{\"$addFields\":{\"avgObjSize\":{\"$cond\":{\"if\":{\"$ne\":[\"$count\",0]},\"then\":{\"$divide\":[\"$unscaledCollSize\","
        "{\"$toDouble\":\"$count\"}]},\"else\":0}}}}]");
    cr_assert_not_null(strstr(got, "\"capped\":false,\"count\":5,"), "%s", got);
    cr_assert_not_null(strstr(got, "\"nindexes\":1,\"storageSizeType\":\"long\""), "%s", got);
    free(got);
    got = run(vendas,
        "[{\"$collStats\":{\"storageStats\":{}}},{\"$project\":{\"indexSizes\":{\"$objectToArray\":\"$storageStats.indexSizes\"}}},"
        "{\"$unwind\":\"$indexSizes\"},{\"$group\":{\"_id\":\"$indexSizes.k\",\"size\":{\"$sum\":{\"$toDouble\":\"$indexSizes.v\"}}}}]");
    cr_assert_not_null(strstr(got, "\"_id\":\"_id_\""), "%s", got);
    free(got);
}