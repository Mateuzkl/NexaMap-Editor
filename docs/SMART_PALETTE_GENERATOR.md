# Smart Palette Generator

NexaMap cruza o ID de item da sessão com o Client ID informado no OTB e os Sprite IDs do DAT/SPR. O XML do servidor enriquece os nomes e as propriedades usados pela classificação. O editor conserva o mesmo ID de item no mapa. Client IDs e Sprite IDs servem para localizar e validar a aparência.

## Abrir um workspace

1. Selecione a raiz do servidor. O detector procura `items.otb`, `items.xml` e mapas pelos caminhos conhecidos. A restauração de um cliente clássico também examina a raiz e as subpastas imediatas do workspace quando falta um cliente configurado. Se houver mais de um candidato compatível, selecione a pasta do cliente.
2. Abra o mapa com o workspace ativo. O NexaMap lê o OTFI quando presente, incluindo os nomes dos arquivos, o formato estendido e a transparência.
3. Escolha um grupo **Smart - …** em **Terrain**, **Doodad** ou **Item**. A aba **RAW** reúne todos os grupos gerados e abre por padrão quando não há grupos de terreno. Clientes clássicos com extensões declaradas no OTFI ou IDs de itens acima de 65535 geram os grupos ao carregar. O comando MCP `workspace_palette` também pode gerá-los em sessões clássicas convencionais e de appearances.

Os grupos usam evidências do próprio workspace. Por exemplo, uma transição de andar acompanhada de um nome de escada pode entrar em **Stairs**. Itens sem aparência resolvida ou sem evidência suficiente aparecem em **Uncategorized**. **Smart - RAW** preserva o acesso direto a todos os itens que representam recursos reais.

As categorias geradas usam os brushes RAW da sessão. Isso evita inferir alinhamentos, variantes ou regras de autoborder apenas pelo nome de um item. Um workspace personalizado pode fornecer `nexamap.materials.xml` na raiz para carregar seus próprios brushes e bordas pelo leitor de materiais existente.

## Classificar e revisar

Clique com o botão direito num item RAW e escolha **Set Smart Palette Category…**. O editor grava a escolha na pasta de dados do usuário, associada à raiz do servidor e à pasta do cliente. A escolha acompanha o item enquanto o seu Client ID continuar igual. Uma alteração no mapeamento exige revisão.

O comando `inspect_workspace_asset` retorna IDs, dimensões, propriedades, categoria e estado da primeira imagem. Ele distingue aparência ausente, referência ausente, decodificação pendente, falha de decodificação e primeiro quadro transparente. Um primeiro quadro transparente pode ser válido em um item animado ou técnico.

`learn_workspace_borders` reutiliza Border Learning para examinar uma região do andar ativo solicitado. A resposta inclui a transição com mais observações, alternativas e confiança por posição de borda. Use **Border Learning** e **Border Workspace** para examinar a prévia e confirmar as regras antes de usá-las.

## Alterações em disco

O editor consulta tamanho e data dos arquivos de recursos a cada 1,5 segundo e espera duas observações iguais antes de indicar uma alteração. Um workspace em outra aba pode carregar a nova versão com os recursos da primeira aba ainda disponíveis. A troca automática de recursos de um mapa aberto e a atualização incremental de metadados do XML permanecem pendentes.

## Ferramentas MCP

| Ferramenta | Operação |
| --- | --- |
| `validate_workspace_assets` | Conta referências ausentes e retorna uma amostra das inconsistências do catálogo atual. |
| `inspect_workspace_asset` | Inspeciona o item e a aparência pelos IDs da sessão ativa. |
| `workspace_palette` | Gera grupos ou salva uma classificação manual. Requer permissão de escrita e a sessão ativa. |
| `learn_workspace_borders` | Retorna uma proposta de borda para revisão, com evidências e confiança. |
| `editor_resource_metrics` | Retorna memória contabilizada do histórico, cache de miniaturas e estado dos recursos. |
| `map_render_metrics` | Retorna métricas do último quadro e tamanhos dos buffers de cache da aba ativa. |
| `map_validate` | Valida uma região pelo fluxo MCP existente. |
