# Conversational search

Conversational search lets Manticore Buddy answer questions over an existing vectorized table. Buddy retrieves relevant rows and sends them to an LLM along with the conversation history. We recommend hybrid retrieval for conversational search because it combines keyword matching with vector similarity. Buddy uses `knn` when you omit `search_strategy`.

It is managed from SQL with:

* `CREATE CHAT MODEL`
* `SHOW CHAT MODELS`
* `DESCRIBE CHAT MODEL`
* `DROP CHAT MODEL`
* `CALL CHAT`

Conversation calls are also available through the HTTP JSON `/search` endpoint. Chat model management remains SQL-only.

## Before you start

You need a vectorized table and an LLM provider. The table requirements are covered below. Provider credentials can be set in `CREATE CHAT MODEL` with `api_key`, or supplied through the matching environment variable, such as `OPENAI_API_KEY`.

## How it works

When `CALL CHAT` runs, Buddy builds a retrieval-augmented answer in this order:

1. Buddy loads the chat model.
2. Buddy loads the conversation history for the supplied conversation UUID. If no UUID is supplied, it creates one.
3. The LLM uses the message and conversation history to decide whether to search. For a search request, it rewrites the message into a standalone question.
4. When retrieval is needed, Buddy selects a `FLOAT_VECTOR` field and runs the requested search strategy.
5. Buddy builds the LLM context from the retrieved rows using the vector field’s `from='...'` source fields.
6. The configured LLM generates the answer using the conversation history, any retrieved context, and any `custom_prompt` instructions.
7. Buddy saves the user message and the assistant reply in the conversation history.

The fifth argument of `CALL CHAT` is called `fields` internally, but for conversational search it means the vector field used by `knn(...)`. It is not a list of fields to return. Buddy selects rows with `SELECT *`, then removes vector columns from the `sources` payload so the response does not include large embedding values.

## Table requirements

The table must have at least one `FLOAT_VECTOR` field configured for [auto embeddings](../Searching/KNN.md#Auto-Embeddings-%28Recommended%29). The vector field must include `from='...'`, because Buddy uses those source fields as LLM context.

The examples below use `onnx-models/all-MiniLM-L12-v2-onnx`, which runs through the recommended ONNX path and does not require an embedding API key.

<!-- example conversational_search_create_table -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
CREATE TABLE docs (
    id BIGINT,
    title TEXT,
    content TEXT,
    embedding FLOAT_VECTOR
        knn_type='hnsw'
        hnsw_similarity='cosine'
        model_name='onnx-models/all-MiniLM-L12-v2-onnx'
        from='title,content'
) TYPE='rt';

INSERT INTO docs(id, title, content) VALUES
    (1, 'Vector search', 'Vector search compares embeddings to find semantically similar documents.'),
    (2, 'Full-text search', 'Full-text search matches terms and phrases in indexed text.');
```

<!-- end -->

If `CALL CHAT` does not specify a vector field, Buddy uses the first `FLOAT_VECTOR` field found in the table definition.

## Creating a chat model

Use `CREATE CHAT MODEL` to store the LLM provider, model id, and retrieval settings.

<!-- example conversational_search_create_model -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
CREATE CHAT MODEL assistant (
    model='openai:gpt-4o-mini'
);
```


<!-- intro -->
##### JSON:

<!-- request JSON -->

```bash
curl -s -X POST 'http://localhost:9308/sql?mode=raw' \
  -H 'Content-Type: text/plain' \
  -d "CREATE CHAT MODEL assistant (model='openai:gpt-4o-mini')"
```

<!-- end -->

You can also set provider options and retrieval limits:

<!-- example conversational_search_create_model_extended -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
CREATE CHAT MODEL support_assistant (
    model='openai:gpt-4o-mini',
    api_key='your-azure-entra-token',
    base_url='https://YOUR-RESOURCE-NAME.openai.azure.com/openai/v1/responses',
    timeout=60,
    retrieval_limit=5,
    max_document_length=3000
);
```


<!-- intro -->
##### JSON:

<!-- request JSON -->

```bash
curl -s -X POST 'http://localhost:9308/sql?mode=raw' \
  -H 'Content-Type: text/plain' \
  -d "CREATE CHAT MODEL support_assistant (model='openai:gpt-4o-mini', api_key='your-azure-entra-token', base_url='https://YOUR-RESOURCE-NAME.openai.azure.com/openai/v1/responses', timeout=60, retrieval_limit=5, max_document_length=3000)"
```

<!-- end -->

Common options:

| Option | Required | Description |
|---|---:|---|
| `model` | Yes | LLM model id in `provider:model` format. |
| `description` | No | Stored description. |
| `custom_prompt` | No | Prompt instructions used to build the answer from the retrieved context and conversation history. If set, it must be non-empty and at most 32768 bytes. |
| `api_key` | No | Provider API key passed to the `llm` extension. |
| `base_url` | No | Provider or proxy base URL. |
| `timeout` | No | LLM request timeout, `1..65536`. |
| `retrieval_limit` | No | Maximum number of retrieved documents, `1..50` (default `5`). |
| `max_document_length` | No | Per-document context limit. `0` disables truncation; `100..65536` truncates; default is `2000`. |

Chat model names may contain only letters, numbers, and underscores.

The `model` option must use `provider:model` format:

```sql
model='openai:gpt-4o-mini'
```

Provider `api_key` is optional if the provider key is already available in Buddy's environment. For example, a Docker Compose service can pass provider keys like this:

```yaml
environment:
  - OPENAI_API_KEY=${OPENAI_API_KEY}
  - OPENROUTER_API_KEY=${OPENROUTER_API_KEY}
```

If `api_key` is not set in `CREATE CHAT MODEL`, the `llm` extension can use the matching provider environment variable. Set `api_key` in the chat model only when you need this model to use a different key.

## Local OpenAI-compatible models

LM Studio can run local models with Conversational Search. For a local model identifier that is not in the `openai:*` catalog, use the `openrouter:*` transport with LM Studio's Chat Completions endpoint. When Buddy runs in Docker, use `host.docker.internal` to reach the server on the host.

<!-- example conversational_search_create_local_model -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
CREATE CHAT MODEL local_assistant (
    model='openrouter:google_gemma-4-e4b-it',
    api_key='lm-studio',
    base_url='http://host.docker.internal:1234/v1/chat/completions',
    timeout=60,
    retrieval_limit=5
);
```

<!-- end -->

`api_key` is a non-secret placeholder accepted by LM Studio; do not use a real provider key for a local server. The `llm` extension validates the model portion of `openai:*` against its supported OpenAI model names, so `openai:google_gemma-4-e4b-it` is rejected even when LM Studio has that model loaded. The `openrouter:*` transport accepts the local identifier and can target an OpenAI-compatible Chat Completions server through `base_url`. Conversational Search requires the local model to reliably return an OpenAI function call for Buddy's routing schema. Test it with `CALL CHAT`; basic text completion or a simple tool-call test alone is not sufficient.

## CALL CHAT syntax

```sql
CALL CHAT(
    'query',
    'table',
    'model_name',
    'conversation_uuid',
    'vector_field',
    'search_strategy'
);
```

Arguments are positional only:

| Position | Argument | Required | Description |
|---:|---|---:|---|
| 1 | `query` | Yes | User question. |
| 2 | `table` | Yes | Table to search. |
| 3 | `model_name` | Yes | Chat model name. |
| 4 | `conversation_uuid` | No | Existing conversation id, or an empty string. |
| 5 | `fields` / vector field | No | `FLOAT_VECTOR` field used in `knn(...)`. |
| 6 | `search_strategy` | No | `knn` (default) or `hybrid`. |

The table argument must be a plain table identifier, optionally qualified as `database.table`. The vector field argument must be a plain field identifier.

## Customizing answers and citations

When Buddy sends a request to the LLM, it combines answer instructions with data sections containing the current conversation history, retrieved context, and user query. By default, Buddy provides the answer instructions. Set `custom_prompt` in `CREATE CHAT MODEL` to replace those default instructions with your own. The value must contain non-whitespace text and must not exceed 32768 bytes. Buddy still appends the history, context, and query sections after your custom instructions, so write the prompt to explain how the LLM should use those sections.

For example, to make every response item cite the source row that supports it, create a model with a prompt like this:

```sql
CREATE CHAT MODEL cited_assistant (
    model='openai:gpt-4o-mini',
    custom_prompt='You are a context-only answer writer.

Answer using only the provided context. Do not use outside knowledge, memory, assumptions, or unsupported facts.

Keep the answer concise and under 4096 tokens.

Citation rules:
- Every item must end with a citation.
- Never include a reference ID within the item itself.
- In the end of the item, append the reference context ID (`context[].id`) in the format `[ref:<id>]`.
- Do not duplicate the references in the end of the whole answer.

If the provided context does not contain enough information, answer exactly:

I don\'t have enough information in the provided context to answer.'
);
```

## Asking questions

Use `CALL CHAT` with a query, a table, and a chat model.

<!-- example conversational_search_call_chat -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
CALL CHAT(
    'What is vector search?',
    'docs',
    'assistant'
);
```


<!-- intro -->
##### HTTP:

<!-- request HTTP -->

```bash
curl -s -X POST http://localhost:9308/search \
  -H 'Content-Type: application/json' \
  -d '{
    "chat": {
      "query": "What is vector search?",
      "table": "docs",
      "model_name": "assistant"
    }
  }'
```

<!-- end -->

To continue a conversation, pass the same conversation UUID:

<!-- example conversational_search_continue_chat -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
CALL CHAT(
    'Can you explain it with an example?',
    'docs',
    'assistant',
    'docs-chat-001'
);
```


<!-- intro -->
##### HTTP:

<!-- request HTTP -->

```bash
curl -s -X POST http://localhost:9308/search \
  -H 'Content-Type: application/json' \
  -d '{
    "chat": {
      "query": "Can you explain it with an example?",
      "table": "docs",
      "model_name": "assistant",
      "conversation_uuid": "docs-chat-001"
    }
  }'
```

<!-- end -->

To search a specific vector field, pass it as the fifth argument:

<!-- example conversational_search_vector_field -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
CALL CHAT(
    'Find documents where the title is about vector search',
    'docs',
    'assistant',
    '',
    'title_embedding'
);
```


<!-- intro -->
##### HTTP:

<!-- request HTTP -->

```bash
curl -s -X POST http://localhost:9308/search \
  -H 'Content-Type: application/json' \
  -d '{
    "chat": {
      "query": "Find documents where the title is about vector search",
      "table": "docs",
      "model_name": "assistant",
      "conversation_uuid": "",
      "vector_field": "title_embedding"
    }
  }'
```

<!-- end -->

When the fifth argument is present, Buddy checks that the field exists and is a `FLOAT_VECTOR`. If the argument is omitted, Buddy detects the first `FLOAT_VECTOR` field from `SHOW CREATE TABLE`.


## HTTP JSON syntax

Conversation calls are available over HTTP JSON through the standard `/search` endpoint.

Ask a question:

<!-- example conversational_search_http_chat -->

<!-- intro -->
##### HTTP:

<!-- request HTTP -->

```bash
curl -s -X POST http://localhost:9308/search \
  -H 'Content-Type: application/json' \
  -d '{
    "chat": {
      "query": "What is vector search?",
      "table": "docs",
      "model_name": "assistant",
      "conversation_uuid": "docs-chat-001",
      "vector_field": "embedding"
    }
  }'
```

<!-- end -->

Required fields in the `chat` object are `query`, `table`, and `model_name`. Optional fields are `conversation_uuid`, `vector_field`, and `search_strategy`. The strategy accepts `knn` (default) or `hybrid`. `vector_field` is the HTTP JSON name for the fifth SQL `CALL CHAT` argument. The legacy JSON field name `fields` is accepted as an alias, but a request must not include both `vector_field` and `fields`.


HTTP JSON conversation responses contain the same logical columns as `CALL CHAT`: `conversation_uuid`, `user_query`, `search_query`, `response`, and `sources`. `sources` is returned as a JSON string containing retrieved source rows.


## Hybrid retrieval

Pass `hybrid` as the sixth SQL argument or set `"search_strategy": "hybrid"` inside the HTTP `chat` object. In SQL, pass empty strings for the fourth and fifth arguments to start a new conversation and let Buddy select the vector field.

<!-- example conversational_search_hybrid -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
CALL CHAT('How does full-text search match phrases?', 'docs', 'assistant', '', '', 'hybrid');
```

<!-- intro -->
##### HTTP:

<!-- request HTTP -->

```bash
curl -s -X POST http://localhost:9308/search \
  -H 'Content-Type: application/json' \
  -d '{
    "chat": {
      "query": "How does full-text search match phrases?",
      "table": "docs",
      "model_name": "assistant",
      "search_strategy": "hybrid"
    }
  }'
```

<!-- end -->

In hybrid mode, the LLM generates a standalone question for KNN and up to four terms or phrases for full-text matching. The first term is required for a full-text match. Additional terms can improve the full-text rank. Buddy searches the table’s indexed text fields and combines the full-text and KNN candidates using [Reciprocal Rank Fusion (RRF)](../Searching/Hybrid_search.md). Hybrid retrieval skips the KNN distance threshold, so documents found through full-text matching alone can contribute to the answer.

## Search and context details

Both strategies return up to `retrieval_limit` rows. KNN applies a distance threshold of `0.8` to the main search and includes `knn_dist` in each source row. Hybrid search includes `hybrid_score`.

Buddy uses the retrieved rows as LLM context and returns them in `sources` with `FLOAT_VECTOR` columns removed. For messages that require no retrieval, such as greetings, `search_query` is empty and `sources` contains the JSON string `[]`.

`max_document_length` limits how much text from each source row can be sent to the LLM. Use `0` to disable truncation; otherwise use a value from `100` to `65536`.

## Response

`CALL CHAT` returns one row:

| Column | Description |
|---|---|
| `conversation_uuid` | Existing or generated conversation id. |
| `user_query` | Original user query. |
| `search_query` | Standalone search query used for retrieval. |
| `response` | LLM answer as generated. |
| `sources` | JSON string containing retrieved source rows. |

Example response shape:

```json
{
  "conversation_uuid": "docs-chat-001",
  "user_query": "What is vector search?",
  "search_query": "vector search, embeddings, similarity search",
  "response": "Vector search finds similar items by comparing embeddings...",
  "sources": "[{\"id\":1,\"title\":\"Vector Search\",\"content\":\"...\",\"knn_dist\":0.12}]"
}
```

Vector fields are not included in `sources`. If you want source citations, add citation instructions to `custom_prompt`; the source row `id` is available in the context and `sources` payload.

## Managing chat models

List models:

<!-- example conversational_search_show_models -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
SHOW CHAT MODELS;
```



<!-- intro -->
##### JSON:

<!-- request JSON -->

```bash
curl -s -X POST 'http://localhost:9308/sql?mode=raw' \
  -H 'Content-Type: text/plain' \
  -d "SHOW CHAT MODELS"
```

<!-- end -->

Describe a model:

<!-- example conversational_search_describe_model -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
DESCRIBE CHAT MODEL assistant;
```



<!-- intro -->
##### JSON:

<!-- request JSON -->

```bash
curl -s -X POST 'http://localhost:9308/sql?mode=raw' \
  -H 'Content-Type: text/plain' \
  -d "DESCRIBE CHAT MODEL assistant"
```

<!-- end -->

Drop a model:

<!-- example conversational_search_drop_model -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
DROP CHAT MODEL assistant;
```



<!-- intro -->
##### JSON:

<!-- request JSON -->

```bash
curl -s -X POST 'http://localhost:9308/sql?mode=raw' \
  -H 'Content-Type: text/plain' \
  -d "DROP CHAT MODEL assistant"
```

<!-- end -->

Drop safely:

<!-- example conversational_search_drop_model_if_exists -->

<!-- intro -->
##### SQL:

<!-- request SQL -->

```sql
DROP CHAT MODEL IF EXISTS assistant;
```



<!-- intro -->
##### JSON:

<!-- request JSON -->

```bash
curl -s -X POST 'http://localhost:9308/sql?mode=raw' \
  -H 'Content-Type: text/plain' \
  -d "DROP CHAT MODEL IF EXISTS assistant"
```

<!-- end -->

`SHOW CHAT MODELS` returns `name`, `model`, and `created_at`. `DESCRIBE CHAT MODEL` returns `property` and `value`; stored API keys are shown as `HIDDEN`.

Dropping a chat model also drops that model's conversation history table. Conversation history is stored per model and written with a 30-day TTL.
