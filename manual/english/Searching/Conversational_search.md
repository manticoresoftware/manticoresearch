# Conversational search

Conversational search lets Manticore answer questions over an existing vectorized table. Manticore retrieves relevant rows and sends them to an LLM along with the conversation history. We recommend hybrid retrieval for conversational search because it combines keyword matching with vector similarity. Manticore uses `knn` when you omit `search_strategy`.

It is managed from SQL with:

* `CREATE CHAT MODEL`
* `SHOW CHAT MODELS`
* `DESCRIBE CHAT MODEL`
* `DROP CHAT MODEL`
* `CALL CHAT`

Conversation calls are also available through the HTTP JSON `/search` endpoint. Chat model management remains SQL-only.

## Before you start

You need a vectorized table and an LLM provider (see [Supported providers](../Searching/Conversational_search.md#Supported-providers)). The table requirements are covered below. Provider credentials can be set in `CREATE CHAT MODEL` with `api_key`, or supplied through the provider's environment variable of `searchd`. Chat models are stored in `system` tables, so `searchd` must run with `data_dir`.

### Supported providers

A model is written as `provider:model`. The provider name is not case sensitive. `searchd` reads the key and the address from its environment variables; `base_url` of a model overrides the address.

| Provider | Key variable | Address variable |
| --- | --- | --- |
| `openai` | `OPENAI_API_KEY` | `OPENAI_API_URL` |
| `openrouter` | `OPENROUTER_API_KEY` | `OPENROUTER_API_URL` |
| `anthropic` | `ANTHROPIC_API_KEY` | `ANTHROPIC_API_URL` |
| `alibaba` | `ALIBABA_API_KEY` | `ALIBABA_API_URL` |
| `byteplus` | `BYTEPLUS_API_KEY` | `BYTEPLUS_API_URL` |
| `cerebras` | `CEREBRAS_API_KEY` | `CEREBRAS_API_URL` |
| `deepseek` | `DEEPSEEK_API_KEY` | `DEEPSEEK_API_URL` |
| `featherless` | `FEATHERLESS_API_KEY` | `FEATHERLESS_API_URL` |
| `fireworks` | `FIREWORKS_API_KEY` | `FIREWORKS_API_URL` |
| `google-studio` | `GOOGLE_STUDIO_API_KEY` | `GOOGLE_STUDIO_API_URL` |
| `groq` | `GROQ_API_KEY` | `GROQ_API_URL` |
| `hetzner` | `HETZNER_API_KEY` | `HETZNER_API_URL` |
| `inception` | `INCEPTION_API_KEY` | `INCEPTION_API_URL` |
| `isoquant` | `ISOQUANT_API_KEY` | `ISOQUANT_API_URL` |
| `local` | `LOCAL_API_KEY` (optional) | `LOCAL_API_URL` |
| `meta` | `META_API_KEY` or `MODEL_API_KEY` | `META_API_URL` |
| `minimax` | `MINIMAX_API_KEY` | `MINIMAX_API_URL` |
| `moonshot` or `kimi` | `MOONSHOT_API_KEY` | `MOONSHOT_API_URL` |
| `nvidia` | `NVIDIA_API_KEY` | `NVIDIA_API_URL` |
| `ollama` | `OLLAMA_API_KEY` (optional) | `OLLAMA_API_URL` |
| `opencode-go` | `OPENCODE_API_KEY` | `OPENCODE_GO_API_URL` |
| `opencode-zen` | `OPENCODE_API_KEY` | `OPENCODE_ZEN_API_URL` |
| `reflection` | `REFLECTION_API_KEY` | `REFLECTION_API_URL` |
| `tinker` | `TINKER_API_KEY` | `TINKER_API_URL` |
| `together` | `TOGETHER_API_KEY` | `TOGETHER_API_URL` |
| `webwright` | `WEBWRIGHT_API_KEY` | `WEBWRIGHT_API_URL` |
| `xai` | `XAI_API_KEY` | `XAI_API_URL` |
| `xiaomi` | `XIAOMI_API_KEY` | `XIAOMI_API_URL` |
| `zai` | `ZAI_API_KEY` | `ZAI_API_URL` |

Requests to `anthropic` and `minimax` use the Anthropic Messages format, requests to `openai` and `xai` the OpenAI Responses format, and all others the Chat Completions format. `local` asks `http://localhost:11434/v1/chat/completions` unless another address is set. Providers that need request signing or a login, such as `amazon`, `google-vertex`, `cloudflare` and `chatgpt`, are not supported.

Sampling settings are not sent to models which refuse them, such as `openai:gpt-5*` and the `o1`-`o4` series. A reply with status 429 or 5xx is retried up to 3 times with growing pauses, within the `timeout` of the model.

## How it works

When `CALL CHAT` runs, Manticore builds a retrieval-augmented answer in this order:

1. Manticore loads the chat model.
2. Manticore loads the conversation history for the supplied conversation UUID. If no UUID is supplied, it creates one.
3. The LLM uses the message and conversation history to decide whether to search. For a search request, it rewrites the message into a standalone question.
4. When retrieval is needed, Manticore selects a `FLOAT_VECTOR` field and runs the requested search strategy.
5. Manticore builds the LLM context from the retrieved rows using the vector field’s `from='...'` source fields.
6. The configured LLM generates the answer using the conversation history, any retrieved context, and any `custom_prompt` instructions.
7. Manticore saves the user message and the assistant reply in the conversation history.

The fifth argument of `CALL CHAT` is called `fields` internally, but for conversational search it means the vector field used by `knn(...)`. It is not a list of fields to return. Manticore selects all columns of the found rows, then removes vector columns from the `sources` payload so the response does not include large embedding values.

## Table requirements

The table must have at least one `FLOAT_VECTOR` field configured for [auto embeddings](../Searching/KNN.md#Auto-Embeddings-%28Recommended%29). The vector field must include `from='...'`, because Manticore uses those source fields as LLM context.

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

If `CALL CHAT` does not specify a vector field, Manticore uses the first `FLOAT_VECTOR` field of the table.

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
| `api_key` | No | Provider API key. It is shown as `HIDDEN` and masked in the logged statement. |
| `base_url` | No | The full address that requests are sent to. The default is the value of the provider's address variable, or else the public address of the provider. |
| `timeout` | No | LLM request timeout in seconds, `1..65536` (default `60`). |
| `retrieval_limit` | No | Maximum number of retrieved documents, `1..50` (default `5`). |
| `max_document_length` | No | Per-document context limit. `0` disables truncation; `100..65536` truncates; default is `2000`. |

Chat model names may contain only letters, numbers, and underscores, must not start with a digit, and are case-insensitive. String values are written in single quotes.

The `model` option must use `provider:model` format:

```sql
model='openai:gpt-4o-mini'
```

Provider `api_key` is optional if the provider key is already available in the environment of `searchd`. For example, a Docker Compose service can pass provider keys like this:

```yaml
environment:
  - OPENAI_API_KEY=${OPENAI_API_KEY}
  - OPENROUTER_API_KEY=${OPENROUTER_API_KEY}
```

If `api_key` is not set in `CREATE CHAT MODEL`, Manticore uses the matching provider environment variable. Set `api_key` in the chat model only when you need this model to use a different key. Without `base_url` a key is required: if neither is set, `CALL CHAT` fails and sends nothing to the provider.

A key set with `api_key` is stored as readable text in the table `system.chat_model_<model name>`. Without authentication, anyone who can connect to `searchd` can read it with a `SELECT`. With authentication enabled, only users with the `admin` permission can access that table directly, while users with `read` permission on the model can still use it in `CALL CHAT`, `SHOW CHAT MODELS` and `DESCRIBE CHAT MODEL`. To keep the key out of the table, leave `api_key` unset and pass it in the environment variable.

The key from the environment belongs to the server. With authentication enabled, `CREATE CHAT MODEL` with its own `base_url` and without `api_key` therefore needs the `admin` permission: a model with its own `base_url` needs its own `api_key`.

## Local OpenAI-compatible models

LM Studio can run local models with Conversational Search. For a local model identifier that is not in the `openai:*` catalog, use the `openrouter:*` transport with LM Studio's Chat Completions endpoint. When Manticore runs in Docker, use `host.docker.internal` to reach the server on the host.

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

`api_key` is a non-secret placeholder accepted by LM Studio; do not use a real provider key for a local server. `openai:*` sends requests in the format of the OpenAI Responses API, while `openrouter:*` sends Chat Completions requests, which OpenAI-compatible servers accept through `base_url`. Conversational Search requires the local model to reliably return an OpenAI function call for the routing schema. Test it with `CALL CHAT`; basic text completion or a simple tool-call test alone is not sufficient.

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

When Manticore sends a request to the LLM, it combines answer instructions with data sections containing the current conversation history, retrieved context, and user query. By default, Manticore provides the answer instructions. Set `custom_prompt` in `CREATE CHAT MODEL` to replace those default instructions with your own. The value must contain non-whitespace text and must not exceed 32768 bytes. Manticore still appends the history, context, and query sections after your custom instructions, so write the prompt to explain how the LLM should use those sections.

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

When the fifth argument is present, Manticore checks that the field exists and is a `FLOAT_VECTOR`. If the argument is omitted, Manticore takes the first `FLOAT_VECTOR` field of the table.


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

Pass `hybrid` as the sixth SQL argument or set `"search_strategy": "hybrid"` inside the HTTP `chat` object. In SQL, pass empty strings for the fourth and fifth arguments to start a new conversation and let Manticore select the vector field.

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

In hybrid mode, the LLM generates a standalone question for KNN and up to four terms or phrases for full-text matching. The first term is required for a full-text match. Additional terms can improve the full-text rank. Manticore searches the table’s indexed text fields and combines the full-text and KNN candidates using [Reciprocal Rank Fusion (RRF)](../Searching/Hybrid_search.md). Hybrid retrieval skips the KNN distance threshold, so documents found through full-text matching alone can contribute to the answer.

## Search and context details

Both strategies return up to `retrieval_limit` rows. KNN applies a distance threshold of `0.8` to the main search and includes `knn_dist` in each source row. Hybrid search includes `hybrid_score`.

Manticore uses the retrieved rows as LLM context and returns them in `sources` with `FLOAT_VECTOR` columns removed. For messages that require no retrieval, such as greetings, `search_query` is empty and `sources` contains the JSON string `[]`.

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
