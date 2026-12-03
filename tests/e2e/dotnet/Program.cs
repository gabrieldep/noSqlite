// End-to-end checks of nosqlited with the official MongoDB .NET driver:
// typed CRUD, LINQ, indexes, aggregation, cursors and the expected errors.
// Usage: dotnet run --project tests/e2e/dotnet -- [connection string] [--seed]
// Exit code 0 when every check passes. The checks use (and drop) their own
// database; --seed only creates the sample database nosqlite_demo.

using MongoDB.Bson;
using MongoDB.Bson.Serialization.Attributes;
using MongoDB.Driver;

var seedOnly = args.Contains("--seed");
var positional = args.Where(a => !a.StartsWith("--")).ToArray();
var uri = positional.Length > 0 ? positional[0]
        : Environment.GetEnvironmentVariable("NOSQLITE_URI") ?? "mongodb://127.0.0.1:27017";
if (seedOnly)
{
    return await Seed.Run(uri);
}
var failures = 0;

void Check(bool condition, string what)
{
    Console.WriteLine($"{(condition ? "ok  " : "FAIL")} {what}");
    if (!condition)
    {
        failures++;
    }
}

async Task Expect<TException>(string what, Func<Task> action, Func<TException, bool>? accept = null)
    where TException : Exception
{
    try
    {
        await action();
        Check(false, $"{what} (no exception)");
    }
    catch (TException e)
    {
        Check(accept == null || accept(e), $"{what} ({e.GetType().Name}: {e.Message.Split('\n')[0]})");
    }
    catch (Exception e)
    {
        Check(false, $"{what} (unexpected {e.GetType().Name}: {e.Message})");
    }
}

var settings = MongoClientSettings.FromConnectionString(uri);
settings.ServerSelectionTimeout = TimeSpan.FromSeconds(5);
var client = new MongoClient(settings);
var dbName = $"e2e_dotnet_{DateTime.UtcNow:yyyyMMddHHmmss}";
var db = client.GetDatabase(dbName);
Console.WriteLine($"server: {uri}, database: {dbName}");

try
{
    // ---- connection --------------------------------------------------------------
    var ping = await db.RunCommandAsync<BsonDocument>(new BsonDocument("ping", 1));
    Check(ping["ok"].ToDouble() == 1.0, "ping");
    var buildInfo = await client.GetDatabase("admin").RunCommandAsync<BsonDocument>(new BsonDocument("buildInfo", 1));
    Check(buildInfo["version"].AsString.Length > 0, $"buildInfo reports version {buildInfo["version"]}");

    // ---- typed CRUD -------------------------------------------------------------
    var produtos = db.GetCollection<Produto>("produtos");
    var agora = DateTime.UtcNow;
    var caneta = new Produto
    {
        Nome = "Caneta", Categoria = "escritorio", Preco = 2.5, Estoque = 100, Tags = ["azul", "barata"],
        CriadoEm = agora, Fornecedor = new Fornecedor { Nome = "Bic", Pais = "BR" }
    };
    await produtos.InsertOneAsync(caneta);
    Check(caneta.Id != ObjectId.Empty, "InsertOne assigns an ObjectId");

    await produtos.InsertManyAsync(new[]
    {
        new Produto { Nome = "Caderno", Categoria = "escritorio", Preco = 15.9, Estoque = 30, Tags = ["papel"], CriadoEm = agora },
        new Produto { Nome = "Mouse", Categoria = "informatica", Preco = 89.0, Estoque = 12, Tags = ["usb"], CriadoEm = agora },
        new Produto { Nome = "Teclado", Categoria = "informatica", Preco = 150.0, Estoque = 0, Tags = ["usb", "abnt2"], CriadoEm = agora },
        new Produto { Nome = "Cadeira", Categoria = "moveis", Preco = 899.99, Estoque = 3, Tags = [], CriadoEm = agora },
    });
    Check(await produtos.CountDocumentsAsync(FilterDefinition<Produto>.Empty) == 5, "CountDocuments = 5");
    Check(await produtos.EstimatedDocumentCountAsync() == 5, "EstimatedDocumentCount = 5");

    var lida = await produtos.Find(p => p.Id == caneta.Id).SingleAsync();
    Check(lida.Nome == "Caneta" && lida.Fornecedor?.Nome == "Bic" && lida.Tags.Count == 2, "Find by Id round-trips the class");
    Check(Math.Abs((lida.CriadoEm - agora).TotalMilliseconds) < 1, "DateTime round-trips with millisecond precision");

    var caros = await produtos.Find(p => p.Preco > 50).SortByDescending(p => p.Preco).ToListAsync();
    Check(caros.Select(p => p.Nome).SequenceEqual(["Cadeira", "Teclado", "Mouse"]), "Find with filter and sort");

    var pagina = await produtos.Find(FilterDefinition<Produto>.Empty).SortBy(p => p.Nome).Skip(1).Limit(2).ToListAsync();
    Check(pagina.Select(p => p.Nome).SequenceEqual(["Caderno", "Caneta"]), "Skip and Limit");

    var nomes = await produtos.Find(p => p.Tags.Contains("usb"))
        .Project(Builders<Produto>.Projection.Include(p => p.Nome).Exclude(p => p.Id)).ToListAsync();
    Check(nomes.Count == 2 && nomes.All(d => d.ElementCount == 1 && d.Contains("Nome")), "Projection and array match");

    var regex = await produtos.Find(Builders<Produto>.Filter.Regex(p => p.Nome, new BsonRegularExpression("^ca", "i"))).ToListAsync();
    Check(regex.Count == 3, "Regex filter with the i option");

    var upd = await produtos.UpdateOneAsync(p => p.Nome == "Caneta",
        Builders<Produto>.Update.Inc(p => p.Estoque, -10).Set(p => p.Ativo, false).AddToSet(p => p.Tags, "promo"));
    Check(upd.MatchedCount == 1 && upd.ModifiedCount == 1, "UpdateOne with $inc, $set and $addToSet");
    lida = await produtos.Find(p => p.Nome == "Caneta").SingleAsync();
    Check(lida.Estoque == 90 && !lida.Ativo && lida.Tags.Contains("promo"), "the update was applied");

    var many = await produtos.UpdateManyAsync(p => p.Categoria == "informatica", Builders<Produto>.Update.Mul(p => p.Preco, 0.9));
    Check(many.ModifiedCount == 2, "UpdateMany");

    var upsert = await produtos.UpdateOneAsync(p => p.Nome == "Monitor",
        Builders<Produto>.Update.Set(p => p.Preco, 700.0).Set(p => p.Categoria, "informatica"),
        new UpdateOptions { IsUpsert = true });
    Check(upsert.UpsertedId != null && upsert.MatchedCount == 0, "Upsert inserts");

    var replaced = await produtos.ReplaceOneAsync(p => p.Nome == "Cadeira",
        new Produto { Id = (await produtos.Find(p => p.Nome == "Cadeira").SingleAsync()).Id, Nome = "Cadeira", Categoria = "moveis", Preco = 799.0, Estoque = 5 });
    Check(replaced.ModifiedCount == 1, "ReplaceOne");

    var antes = await produtos.FindOneAndUpdateAsync(p => p.Nome == "Mouse",
        Builders<Produto>.Update.Inc(p => p.Estoque, 1),
        new FindOneAndUpdateOptions<Produto> { ReturnDocument = ReturnDocument.After });
    Check(antes?.Estoque == 13, "FindOneAndUpdate returns the new document");

    var removido = await produtos.FindOneAndDeleteAsync(p => p.Nome == "Monitor");
    Check(removido?.Preco == 700.0, "FindOneAndDelete");

    var distinct = await (await produtos.DistinctAsync(p => p.Categoria, FilterDefinition<Produto>.Empty)).ToListAsync();
    Check(distinct.OrderBy(x => x).SequenceEqual(["escritorio", "informatica", "moveis"]), "Distinct");

    // ---- LINQ ---------------------------------------------------------------------
    var linq = produtos.AsQueryable()
        .Where(p => p.Preco > 10 && p.Categoria != "moveis")
        .OrderBy(p => p.Nome)
        .Select(p => new { p.Nome, p.Preco })
        .ToList();
    Check(linq.Select(x => x.Nome).SequenceEqual(["Caderno", "Mouse", "Teclado"]), "LINQ Where/OrderBy/Select");

    var grupos = produtos.AsQueryable()
        .GroupBy(p => p.Categoria)
        .Select(g => new { Categoria = g.Key, Quantidade = g.Count(), Estoque = g.Sum(p => p.Estoque) })
        .OrderBy(g => g.Categoria)
        .ToList();
    Check(grupos.Count == 3 && grupos[1].Categoria == "informatica" && grupos[1].Quantidade == 2 && grupos[1].Estoque == 13,
        "LINQ GroupBy with Count and Sum");
    Check(produtos.AsQueryable().Any(p => p.Nome.StartsWith("Tec")), "LINQ Any with StartsWith");
    Check(produtos.AsQueryable().Count(p => p.Estoque > 0) == 4, "LINQ Count");
    Check(produtos.AsQueryable().Max(p => p.Preco) == 799.0, "LINQ Max");

    // ---- aggregation --------------------------------------------------------------
    var porCategoria = await produtos.Aggregate()
        .Match(p => p.Estoque > 0)
        .Group(p => p.Categoria, g => new { Categoria = g.Key, Valor = g.Sum(p => p.Preco * p.Estoque) })
        .SortByDescending(x => x.Valor)
        .ToListAsync();
    Check(porCategoria.Count == 3 && porCategoria[0].Categoria == "moveis", "Aggregate Match/Group/Sort");

    var unwind = await db.GetCollection<BsonDocument>("produtos").Aggregate()
        .Unwind("Tags")
        .Group(new BsonDocument { { "_id", "$Tags" }, { "n", new BsonDocument("$sum", 1) } })
        .Sort(new BsonDocument("n", -1))
        .ToListAsync();
    Check(unwind.Count > 0 && unwind[0]["_id"].AsString == "usb" && unwind[0]["n"].ToInt32() == 2,
        "Aggregate $unwind and $group on BsonDocument");

    // ---- indexes ------------------------------------------------------------------
    var nomeIndex = await produtos.Indexes.CreateOneAsync(new CreateIndexModel<Produto>(
        Builders<Produto>.IndexKeys.Ascending(p => p.Nome), new CreateIndexOptions { Unique = true }));
    Check(nomeIndex == "Nome_1", "CreateIndex returns the default name");
    await produtos.Indexes.CreateOneAsync(new CreateIndexModel<Produto>(
        Builders<Produto>.IndexKeys.Ascending(p => p.Categoria).Descending(p => p.Preco)));
    var indexes = await (await produtos.Indexes.ListAsync()).ToListAsync();
    Check(indexes.Select(i => i["name"].AsString).SequenceEqual(["_id_", "Nome_1", "Categoria_1_Preco_-1"]), "ListIndexes");

    await Expect<MongoWriteException>("a unique index rejects duplicates",
        () => produtos.InsertOneAsync(new Produto { Nome = "Mouse", Categoria = "x" }),
        e => e.WriteError.Category == ServerErrorCategory.DuplicateKey);

    var bulk = await produtos.BulkWriteAsync(new WriteModel<Produto>[]
    {
        new InsertOneModel<Produto>(new Produto { Nome = "Lapis", Categoria = "escritorio", Preco = 1.0 }),
        new UpdateOneModel<Produto>(Builders<Produto>.Filter.Eq(p => p.Nome, "Lapis"), Builders<Produto>.Update.Set(p => p.Estoque, 50)),
        new DeleteOneModel<Produto>(Builders<Produto>.Filter.Eq(p => p.Nome, "Teclado")),
    });
    Check(bulk.InsertedCount == 1 && bulk.ModifiedCount == 1 && bulk.DeletedCount == 1, "BulkWrite (ordered)");

    await Expect<MongoBulkWriteException<Produto>>("unordered bulk insert reports the failed document and keeps going",
        () => produtos.InsertManyAsync(new[]
        {
            new Produto { Nome = "Lapis", Categoria = "dup" },
            new Produto { Nome = "Borracha", Categoria = "escritorio" },
        }, new InsertManyOptions { IsOrdered = false }),
        e => e.WriteErrors.Count == 1 && e.WriteErrors[0].Index == 0 && e.Result.InsertedCount == 1);

    await produtos.Indexes.DropOneAsync("Categoria_1_Preco_-1");
    Check((await (await produtos.Indexes.ListAsync()).ToListAsync()).Count == 2, "DropIndex");

    // ---- cursors --------------------------------------------------------------------
    var numeros = db.GetCollection<BsonDocument>("numeros");
    await numeros.InsertManyAsync(Enumerable.Range(0, 1000).Select(i => new BsonDocument { { "_id", i }, { "par", i % 2 == 0 } }));
    var soma = 0L;
    var lidos = 0;
    using (var cursor = await numeros.FindAsync(FilterDefinition<BsonDocument>.Empty,
               new FindOptions<BsonDocument> { BatchSize = 64, Sort = new BsonDocument("_id", 1) }))
    {
        while (await cursor.MoveNextAsync())
        {
            foreach (var d in cursor.Current)
            {
                soma += d["_id"].AsInt32;
                lidos++;
            }
        }
    }
    Check(lidos == 1000 && soma == 499500, "a cursor read in batches of 64 (getMore)");
    var deleted = await numeros.DeleteManyAsync(new BsonDocument("par", false));
    Check(deleted.DeletedCount == 500, "DeleteMany");
    var first = await numeros.Find(FilterDefinition<BsonDocument>.Empty).Limit(10).ToListAsync();
    Check(first.Count == 10, "a cursor closed early (Limit)");

    // ---- databases, collections, unsupported features ------------------------------------
    var colecoes = await (await db.ListCollectionNamesAsync()).ToListAsync();
    Check(colecoes.OrderBy(x => x).SequenceEqual(["numeros", "produtos"]), "ListCollectionNames");
    var bancos = await (await client.ListDatabaseNamesAsync()).ToListAsync();
    Check(bancos.Contains(dbName), "ListDatabaseNames");
    await db.CreateCollectionAsync("vazia");
    await db.DropCollectionAsync("vazia");
    Check(!(await (await db.ListCollectionNamesAsync()).ToListAsync()).Contains("vazia"), "CreateCollection and DropCollection");

    await Expect<Exception>("transactions are refused (standalone server)", async () =>
    {
        using var session = await client.StartSessionAsync();
        session.StartTransaction();
        await produtos.InsertOneAsync(session, new Produto { Nome = "Transacao" });
        await session.CommitTransactionAsync();
    });
    await Expect<MongoCommandException>("$lookup is reported as unsupported", () =>
        db.GetCollection<BsonDocument>("produtos").Aggregate()
            .Lookup("numeros", "_id", "_id", "x").ToListAsync(),
        e => e.Code == 40324);
    Check(await produtos.CountDocumentsAsync(p => p.Nome == "Transacao") == 0, "nothing was written by the transaction");
}
catch (Exception e)
{
    Console.WriteLine($"FAIL unexpected exception: {e}");
    failures++;
}
finally
{
    try
    {
        await client.DropDatabaseAsync(dbName);
    }
    catch (Exception e)
    {
        Console.WriteLine($"FAIL dropping the test database: {e.Message}");
        failures++;
    }
}

Console.WriteLine(failures == 0 ? "ALL CHECKS PASSED" : $"{failures} CHECK(S) FAILED");
return failures == 0 ? 0 : 1;

public class Produto
{
    public ObjectId Id { get; set; }
    public string Nome { get; set; } = "";
    public string Categoria { get; set; } = "";
    public double Preco { get; set; }
    public int Estoque { get; set; }
    public bool Ativo { get; set; } = true;
    public List<string> Tags { get; set; } = [];
    [BsonDateTimeOptions(Kind = DateTimeKind.Utc)]
    public DateTime CriadoEm { get; set; }
    [BsonIgnoreIfNull]
    public Fornecedor? Fornecedor { get; set; }
}

public class Fornecedor
{
    public string Nome { get; set; } = "";
    public string Pais { get; set; } = "";
}

// --seed: creates the sample database "nosqlite_demo" (used by
// docs/compass-checklist.md). Nothing is dropped: an existing
// nosqlite_demo is left as it is.
public static class Seed
{
    public static async Task<int> Run(string uri)
    {
        var client = new MongoClient(uri);
        var db = client.GetDatabase("nosqlite_demo");
        var produtos = db.GetCollection<BsonDocument>("produtos");
        if (await produtos.CountDocumentsAsync(FilterDefinition<BsonDocument>.Empty) > 0)
        {
            Console.WriteLine("nosqlite_demo already has data; nothing to do");
            return 0;
        }
        var bic = ObjectId.GenerateNewId();
        await produtos.InsertManyAsync(new[]
        {
            new BsonDocument
            {
                { "nome", "Caneta" }, { "categoria", "escritorio" }, { "preco", 2.5 }, { "estoque", 100 },
                { "tags", new BsonArray { "azul", "barata" } }, { "ativo", true },
                { "fornecedor", new BsonDocument { { "_id", bic }, { "nome", "Bic" }, { "pais", "BR" } } },
                { "criadoEm", new DateTime(2024, 3, 1, 10, 0, 0, DateTimeKind.Utc) },
            },
            new BsonDocument
            {
                { "nome", "Caderno" }, { "categoria", "escritorio" }, { "preco", 15.9 }, { "estoque", 30 },
                { "tags", new BsonArray { "papel" } }, { "ativo", true },
                { "criadoEm", new DateTime(2024, 3, 2, 10, 0, 0, DateTimeKind.Utc) },
            },
            new BsonDocument
            {
                { "nome", "Mouse" }, { "categoria", "informatica" }, { "preco", 89 }, { "estoque", 12 },
                { "tags", new BsonArray { "usb", "sem fio" } }, { "ativo", true },
                { "criadoEm", new DateTime(2024, 4, 10, 8, 30, 0, DateTimeKind.Utc) },
            },
            new BsonDocument
            {
                { "nome", "Teclado" }, { "categoria", "informatica" }, { "preco", 150L }, { "estoque", 0 },
                { "tags", new BsonArray { "usb", "abnt2" } }, { "ativo", false }, { "observacao", BsonNull.Value },
                { "criadoEm", new DateTime(2024, 5, 1, 12, 0, 0, DateTimeKind.Utc) },
            },
            new BsonDocument
            {
                { "nome", "Cadeira" }, { "categoria", "moveis" }, { "preco", new BsonDecimal128(899.99m) },
                { "estoque", 3 }, { "dimensoes", new BsonDocument { { "altura", 1.1 }, { "largura", 0.6 } } },
                { "ativo", true }, { "criadoEm", new DateTime(2024, 6, 15, 9, 0, 0, DateTimeKind.Utc) },
                { "foto", new BsonBinaryData(new byte[] { 0x89, 0x50, 0x4E, 0x47 }) },
                { "codigo", new BsonBinaryData(Guid.Parse("6f9619ff-8b86-d011-b42d-00cf4fc964ff"), GuidRepresentation.Standard) },
            },
        });
        var clientes = db.GetCollection<BsonDocument>("clientes");
        await clientes.InsertManyAsync(new[]
        {
            new BsonDocument { { "_id", 1 }, { "nome", "Ana" }, { "email", "ana@example.com" }, { "cidade", "Recife" } },
            new BsonDocument { { "_id", 2 }, { "nome", "Bruno" }, { "email", "bruno@example.com" }, { "cidade", "Natal" } },
            new BsonDocument { { "_id", 3 }, { "nome", "Carla" }, { "email", "carla@example.com" }, { "cidade", "Recife" }, { "vip", true } },
        });
        var pedidos = db.GetCollection<BsonDocument>("pedidos");
        var random = new Random(42);
        await pedidos.InsertManyAsync(Enumerable.Range(1, 300).Select(i => new BsonDocument
        {
            { "_id", i },
            { "clienteId", 1 + i % 3 },
            { "data", new DateTime(2024, 1, 1, 0, 0, 0, DateTimeKind.Utc).AddHours(i * 7) },
            { "status", (i % 10) switch { 0 => "cancelado", < 4 => "pendente", _ => "entregue" } },
            { "itens", new BsonArray(Enumerable.Range(0, 1 + i % 3).Select(k => new BsonDocument
                {
                    { "produto", new[] { "Caneta", "Caderno", "Mouse", "Teclado", "Cadeira" }[(i + k) % 5] },
                    { "qtd", 1 + random.Next(5) },
                })) },
            { "total", Math.Round(10 + random.NextDouble() * 500, 2) },
        }));
        await produtos.Indexes.CreateOneAsync(new CreateIndexModel<BsonDocument>(
            new BsonDocument("nome", 1), new CreateIndexOptions { Unique = true }));
        await pedidos.Indexes.CreateOneAsync(new CreateIndexModel<BsonDocument>(
            new BsonDocument { { "clienteId", 1 }, { "data", -1 } }));
        Console.WriteLine("created nosqlite_demo: produtos (5), clientes (3), pedidos (300)");
        return 0;
    }
}
