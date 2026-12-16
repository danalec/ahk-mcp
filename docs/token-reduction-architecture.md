# Arquitetura de Redução de Tokens (`ahk-mcp`): Como RAG, DAG e MCP Atuam em Conjunto

## 1. O Problema Original: Por Que Servidores MCP Tradicionais Consomem Muitos Tokens

Quando um agente LLM (Claude, Gemini, OpenCode, Qwen CLI, etc.) interage com servidores MCP ricos em ferramentas como `ahk-mcp.exe` (44 ferramentas nativas + ferramentas agregadas de upstreams como Ghidra, filesystem, etc.), surgem três gargalos diretos de custo e latência:

1. **Inchaço Contínuo do Prompt (`tools/list`)**: Hosts MCP *eager* injetam o JSON Schema de **todas** as ferramentas em **cada turno** da conversa. Expor 40+ ferramentas nativas somadas a dezenas de ferramentas de upstreams consome **8.000 a 40.000+ tokens por turno** antes mesmo da primeira chamada.
2. **Explosão de Contexto por Payloads Grandes**: Saídas de `trace_read`, `profile_get`, `probe_matrix`, `ghydra_decompile` ou servidores upstreams facilmente chegam a **50–300 KB de JSON**, estourando a janela de contexto mesmo quando o agente precisa apenas de 1 linha de erro, 1 hotspot ou 1 endereço de falha.
3. **Latência e Re-envio em Cadeias Seriais**: Fluxos comuns (ex.: *rodar script -> capturar `crashReport` -> rebaser RVA -> sincronizar/descompilar no Ghidra*) exigiam **5 a 8 turnos seriais** de inferência, repetindo todo o histórico e carregando blobs intermediários de volta ao contexto do LLM a cada passo.

---

## 2. Visão Geral da Arquitetura em 3 Camadas

```text
+-----------------------------------------------------------------------------------+
| Agente / Coordenador / Sub-Agentes (pegada mínima de contexto)                    |
|                                                                                   |
|  1) MCP Compacto (--tool-profile compact) -> apenas ~8 ferramentas no tools/list   |
|  2) Tool RAG:    tool_search("decompile crash") -> top-K schemas sob demanda      |
|  3) DAG Engine:  pipeline_run({ nodes, select }) -> 1 turno, execução paralela    |
|  4) Session RAG: artifact_query("art-0001", path|slice|search) -> leitura cirúrgica|
+-----------------------------------------+-----------------------------------------+
                                          | stdio JSON-RPC 2.0 (apenas resumos/IDs)
                                          v
+-----------------------------------------------------------------------------------+
| ahk-mcp.exe (Camada Nativa C++17 /MT — Zero Dependências Externas)                |
|                                                                                   |
|  +-----------------------+  +-----------------------+  +-----------------------+  |
|  | ToolIndex             |  | ArtifactStore         |  | DagExecutor           |  |
|  | (Stage 1: Tool RAG)   |  | (Stage 2: Session RAG)|  | (Stage 3: DAG)        |  |
|  | - BM25 < 1 ms em RAM  |  | - Cache LRU (64 MiB)  |  | - Validação Kahn      |  |
|  | - camel/snake/__      |  | - Spill > maxInline   |  | - ${steps.*} tipado   |  |
|  | - exposure direct/def |  | - path/slice/BM25/re  |  | - Pool paralelo +     |  |
|  | - /v1/embeddings opc. |  | - Handoff art-XXXX    |  |   mutex por sessionId |  |
|  +-----------+-----------+  +-----------+-----------+  +-----------+-----------+  |
|              |                          |                          |              |
|              +--------------------------+--------------------------+              |
|                                         v                                         |
|       ToolRegistry (44 nativas) + RustAhkClient + GhydraClient + UpstreamManager  |
|       + Contenção 3-Lite (ScopedDesktop, RAM elástica, env limpo, --lock-config)  |
+-----------------------------------------------------------------------------------+
```

**Princípio central:** *Os dados intermediários e payloads volumosos permanecem na RAM do `ahk-mcp.exe`; apenas esquemas sob demanda, handles compactos (`art-XXXX`) e campos projetados (`select`) atravessam o pipe `stdio` até o modelo.*

---

## 3. Como Cada Pilar Atua na Redução de Tokens

### 3.1 MCP: Descoberta Progressiva e Roteamento (`--tool-profile`, `exposure`, `tool_call`)
Em vez de enviar todos os schemas em todos os turnos:
- **`--tool-profile compact`** (ou `AHK_MCP_TOOL_PROFILE=compact` / `"toolProfile": "compact"`): reduz `tools/list` de **44+ ferramentas para apenas 8 ferramentas essenciais**:
  `version`, `check`, `run`, `oracle_config`, `tool_search`, `tool_call`, `artifact_query`, `pipeline_run`.
- **`exposure: "direct" | "deferred"` por upstream**: servidores agregados (stdio, TCP, Streamable HTTP) ficam automaticamente como `"deferred"` em modo `compact` (ocultos do `tools/list`, mas indexados), podendo marcar ferramentas críticas como `"direct"`.
- **`tool_call(name, arguments)`**: atua como despachante universal para qualquer ferramenta diferida (nativa ou `<prefix>__<tool>` de upstream), mesmo em hosts MCP que fazem cache estático de `tools/list`.

**Ganho:** Reduz o custo fixo de prompt de ~8k–40k tokens/turno para **~1k–1.5k tokens/turno** (economia de **80%–95%** no overhead base).

---

### 3.2 Tool RAG (`ToolIndex` + `tool_search`): Recuperação Sob Demanda
Quando o agente precisa de uma capacidade específica (ex.: hardware watchpoint, Ghidra ou uma ferramenta de upstream):
- **Indexação em RAM (`< 1 ms`, 0 tokens de LLM):**
  - `TokenizeForSearch` quebra identificadores `snake_case`, `camelCase`, `PascalCase`, pontos e prefixos `__`.
  - BM25 ponderado por campo (`name` 3.0x, `source` + tags de domínio 2.0x, `description` 1.5x, parâmetros 1.0x), com suporte a coringas (`ghydra_*`) e correspondência por prefixo.
  - Reindexação incremental automática via hash FNV-1a do catálogo sempre que `upstream_config` adiciona, remove ou atualiza ferramentas (`tools/list_changed`).
- **Rerank semântico opcional (`rag.embedUrl`):** se configurado com um endpoint `/v1/embeddings` compatível com OpenAI, armazena os vetores em cache por hash do catálogo e faz rerank híbrido (`0.4 * BM25 + 0.6 * cosseno`); se o endpoint estiver offline, degrada silenciosamente para BM25 puro.
- **`include_schema: false` por padrão:** retorna nomes, descrições curtas e listas de parâmetros sem despejar schemas JSON completos a menos que o agente peça.

**Ganho:** O modelo carrega no contexto **apenas os 3–8 schemas relevantes** para o passo atual.

---

### 3.3 Session RAG / Artifact Store (`ArtifactStore` + `artifact_query`): Contenção de Payloads
Impede que uma única resposta grande polua ou estoure a janela de contexto:
- **Spill Automático (`maxInlineBytes`, padrão `12.288` bytes em modo `compact`):**
  - Respostas abaixo do limite retornam inline normalmente.
  - Respostas acima do limite (nativas ou de upstreams, exceto `artifact_query` e `tool_search`, ou quando `"inline": true` é passado explicitamente) são guardadas no cache **LRU em RAM** (teto padrão de 64 MiB) sob um ID (`art-0001`, `art-0002`, ...) e substituídas por um **envelope compacto**:
    - `artifactId`, `totalBytes`, `stats` (chaves de topo, comprimentos de arrays, `eventCount`, `lineCount`) e `summary` (`head`/`tail` resumidos).
- **Consulta Cirúrgica (`artifact_query`):**
  - `mode: "stats"` — metadados estruturais sem carregar o payload.
  - `mode: "path"` — seletor direto JSON (`crashReport.faultLocation`, `trace.events[0..5]`).
  - `mode: "slice"` — paginação por `offset` e `limit` em arrays ou linhas de texto.
  - `mode: "search"` — busca **BM25** ou **regex** (`regex: true`) retornando apenas os itens/linhas relevantes + índices de contexto.
- **Handoff entre Sub-Agentes (`--artifacts-dir` / `persist: true`):** um sub-agente devolve apenas `"art-0007"` + resumo de 1 linha ao agente coordenador, que consulta o artefato apenas se precisar auditar detalhes.

**Ganho:** Respostas de 100 KB+ caem para **~500–1.500 bytes** no histórico, mantendo 100% dos dados consultáveis sob demanda.

---

### 3.4 DAG Declarativo (`DagExecutor` + `pipeline_run`): Execução em 1 Turno com Projeção
Substitui cadeias seriais de chamadas por um grafo declarativo executado inteiramente dentro do `ahk-mcp.exe`:
- **Segurança Estática Pré-Voo:** ordenação topológica de **Kahn** rejeita ciclos, referências `${steps.*}` desconhecidas, recursão, >32 nós e expressões `when` inválidas *antes* de executar qualquer efeito colateral.
- **Encadeamento em RAM sem Passar pelo LLM (`${steps.<id>.<caminho>}`):**
  - Substituição **tipada** quando a string é exatamente `"${steps.crash.crashReport}"` (entrega o objeto JSON inteiro diretamente para `ghydra_sync_crash`, sem serializar nem transitar pelo modelo).
  - Interpolação em string (`"soma=${steps.s1.structuredContent.sum}"`) e variáveis de preset (`${vars.source}`).
- **Condicionais e Tolerância a Falhas:** `when` seguro (`<ref>`, `!<ref>`, `exists(<ref>)`, `==`, `!=`) marca ramos não satisfeitos como `"skipped"` sem quebrar consumidores `on_error: "continue"`.
- **Paralelismo Seguro:** pool de workers (`max_concurrency` 1..8) executa nós independentes em paralelo e serializa automaticamente nós que compartilham o mesmo `session_id` de depuração DBGp.
- **Projeção Radical de Saída (`return_nodes` + `select`):** nós intermediários nunca saem do C++, e `select` extrai apenas os campos desejados dos nós finais (ex.: `["ok", "died", "crashReport.faultLocation"]`), reduzindo a resposta final em **70%–90%**.
- **Presets Reutilizáveis (`"pipelines"` no `oracles.json`):** fluxos validados (como `parity_check`) viram 1 chamada curta com `preset` + `vars`.

---

## 4. Fluxo Completo na Prática (Antes vs. Depois)

**Cenário:** *Rodar script suspeito -> se houver Access Violation, sincronizar backtrace no Ghidra -> retornar apenas código de falha e localização.*

- **Sem esta arquitetura (MCP tradicional):**
  - 4–6 turnos LLM seriais; ~15k tokens de `tools/list` repetidos a cada turno; ~80 KB de `trace` e `crashReport` copiados no histórico -> **~90k–150k tokens totais**.
- **Com MCP Compacto + Tool RAG + Artifact Store + DAG:**
  1. Host inicia com `--tool-profile compact` (8 ferramentas no prompt).
  2. Se precisar descobrir ferramentas, `tool_search("crash ghydra")` retorna apenas os schemas relevantes.
  3. 1 único turno chama `pipeline_run` com nó `run` -> nó `ghydra_sync_crash` (`when: "${steps.run.died} == true"`, `crash_report: "${steps.run.crashReport}"`), `return_nodes: ["run", "sync"]`, `select: {"run": ["died", "faultCode", "crashReport.faultLocation"], "sync": ["ok", "annotations"]}` e `save_artifacts: true`.
  4. Todo o trace bruto fica salvo em RAM (`ArtifactStore`), apenas o veredito enxuto volta para o LLM, e se o agente quiser investigar linhas específicas do trace depois, chama `artifact_query(id, mode="search")`.

| Dimensão | MCP Tradicional | Arquitetura RAG + DAG + MCP (`ahk-mcp`) |
|---|---|---|
| Tokens base de `tools/list` / turno | ~8.000 – 40.000+ | **~1.000 – 1.500** (`compact`) |
| Descoberta de novas ferramentas | Tudo injetado sempre | **Sob demanda (`tool_search` < 1 ms)** |
| Payloads > 12 KB (`trace`/`decompile`) | Despejados inteiros no chat | **Spill LRU (`art-XXXX`) + `artifact_query`** |
| Fluxos multi-etapa | 5–8 turnos seriais | **1 turno (`pipeline_run` paralelo)** |
| Dados intermediários entre etapas | Vão e voltam pelo contexto do LLM | **Ficam na RAM do `ahk-mcp.exe` (`${steps.*}` + `select`)** |
| Isolamento de execução (3-Lite) | Processo/desktop compartilhado | **`ScopedDesktop` + RAM elástica + env sem segredos + `--lock-config`** |
