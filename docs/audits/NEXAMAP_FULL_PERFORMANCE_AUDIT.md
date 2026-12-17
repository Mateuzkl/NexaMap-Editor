# Auditoria de recursos, paletas e desempenho do NexaMap

Referência do código `2a060f9`. A matriz principal foi Windows Release x64, Visual Studio 18, MSVC 14.52, vcpkg estático e o mapa real DBOWORLD. O teste de ciclos abre o arquivo original para leitura e mantém a bancada em uma instalação portátil separada.

## Causas e mudanças

| Área | Causa observada | Alteração |
| --- | --- | --- |
| Materiais | O carregador clássico aplicava um único catálogo histórico de Server IDs a workspaces com mapeamentos distintos. | Carrega grupos gerados em workspaces clássicos estendidos, com opção de materiais próprios. Preserva o fluxo dedicado de Canary/Crystal. |
| Brushes | O resultado de `load()` era ignorado no registro. Paredes aceitavam itens que o OTB classificava como chão. | Respeita o resultado do carregamento de novos brushes, elimina referências ao candidato descartado e recusa chão como variante de parede. |
| IDs | IDs de itens e de aparência eram reduzidos a 16 bits em leitores de materiais e previews. O incremento de um `uint16_t` retornava a zero em intervalos terminados em 65535. | Preserva IDs de 32 bits e percorre somente entradas existentes nos intervalos densos e esparsos. Preserva IDs negativos dos ícones internos via tipo de retorno assinado de 64 bits. |
| `Others` | O maior ID e a quantidade de criaturas podiam coincidir depois de alterações. | Usa revisões dos recursos e invalidação ao carregar ou editar materiais. |
| SPR | O tamanho da tabela era verificado, mas um offset não nulo podia apontar antes dos dados de imagem ou além do arquivo. | Verifica offsets, ignora referências fora da área de imagem e trata imagens truncadas no carregamento em memória. |
| Miniaturas | O teste do tamanho de 16×16 examinava a constante do enum. A fila de descarte repetia sprites e os `wxMemoryDC` permaneciam armazenados. | Usa o tamanho solicitado, cria os DCs sob demanda e aplica LRU aos bitmaps com orçamento de 4 MiB de pixels. |
| Pesquisa | A busca global remontava os resultados a cada texto e reaplicava o filtro na lista. | Guarda a agregação e os nomes normalizados por revisão dos materiais enquanto a busca global está ativa, reaproveitando os resultados já filtrados. |
| Histórico | Acumuladores de 32 bits podiam transbordar antes de alimentar o limite do histórico. | Usa 64 bits, conta a capacidade de vetores e o conteúdo dos tiles, recalcula o lote após undo/redo e adapta o limite ao espaço de memória disponível dentro do máximo configurado. |
| Sincronização | As alterações no disco não eram sinalizadas para todos os pares DAT/SPR/OTFI e OTB/XML ativos. | Registra as impressões por sessão, confirma alterações em duas leituras e preserva os recursos que o mapa está usando. |
| Aprendizado | O scanner de Border Learning descartava referências de 32 bits. | Preserva esses IDs e expõe a prévia, alternativas e confiança pelo MCP. |

Os acumuladores do histórico estimam objetos e capacidades contabilizados pelo editor. Essa métrica não inclui toda a memória privada do processo nem todos os custos de heap dos atributos de itens.

## Revisão dos subsistemas

Foram revistos `gui`, a sessão de recursos, o catálogo de itens, materiais e tilesets, a família de brushes, as duas visualizações das paletas e as definições XML clássicas. A revisão de renderização e memória incluiu o preloader, `graphics`, `map_drawer`, `map_display`, `gl_renderer`, chunks, minimapa, clipboard e a fila de ações. As conclusões de `docs/pr25-full-audit-report.md` serviram para preservar as proteções de sessão, cancelamento e descarte de recursos já introduzidas naquela auditoria.

O preloader espera trabalho por condição e descarta resultados de gerações antigas. Os caches de geometria e buffers GPU já registram revisões e bytes, e a renderização dispõe de trace CSV por viewport. A bancada de abertura e fechamento não sustenta uma mudança nos limites desses caches. O pool de objetos mantém slabs alocados pelo tempo de vida do processo, o que precisa ser distinguido de itens ainda vivos numa investigação de memória.

## Como reproduzir a bancada

Use uma instalação portátil com `editor.cfg` e configure nela a raiz do servidor e a pasta do cliente. Rode o executável a partir do diretório portátil:

```powershell
$env:NEXAMAP_DIAGNOSTICS = '1'
& '.\NexaMap Editor.exe' --benchmark-workspace 'C:\copia-do-workspace\DBOWORLD.otbm' 100
```

A bancada usa o carregador de workspace e o construtor normal do editor OTBM, abre e fecha o editor em cada ciclo e alterna a sessão de recursos com uma sessão vazia. O log registra tempo de abertura, fechamento e troca, Private Bytes, Working Set e contagem GDI após o fechamento. Passe um diretório absoluto que ainda não exista como argumento adicional para salvar e reabrir uma cópia e comparar a quantidade de tiles. As medições cobrem o carregador e o ciclo de vida do editor. Tempos de FPS, frame time, zoom, colagem, edição interativa, CPU ociosa e VRAM total exigem cenários dedicados.

## Medições do DBOWORLD

Os dois executáveis Release x64 concluíram 100 ciclos cada. O arquivo de 20.036.039 bytes carregou 1.967.901 tiles em todos os ciclos. A pesquisa mediu a agregação do catálogo e cinco consultas iguais. A quantidade de entradas mudou porque a branch substituiu os materiais clássicos pelo catálogo do workspace estendido. As medições ocorreram na máquina de desenvolvimento enquanto havia compilações em outros processos.

| Medição | Referência | Branch |
| --- | ---: | ---: |
| Carregamento do workspace, incluindo paletas | 2.256,55 ms | 1.969,64 ms |
| Entradas agregadas para pesquisa | 18.859 | 16.865 |
| Agregação e cinco consultas | 37,56 ms | 24,39 ms |
| Abertura do OTBM, mediana | 1.080,77 ms | 1.377,02 ms |
| Abertura do OTBM, P95 | 5.394,09 ms | 2.099,48 ms |
| Abertura do OTBM, P99 | 42.426,30 ms | 4.404,04 ms |
| Fechamento e troca, mediana | 237,46 ms | 316,11 ms |
| Private Bytes após o primeiro fechamento | 528.277.504 | 525.926.400 |
| Private Bytes após o centésimo fechamento | 661.176.320 | 658.665.472 |
| Working Set após o centésimo fechamento | 677.101.568 | 676.462.592 |
| Handles GDI após o fechamento | 213 em todos os ciclos | 213 em todos os ciclos |

A branch levou menos tempo nas cinco consultas e mais tempo na mediana de abertura e de fechamento nessa execução. Os picos de abertura da referência coincidiram com carga concorrente. Em uma repetição curta de cinco ciclos por versão após os builds, a mediana de abertura foi de 866,67 ms na referência e 880,20 ms na branch. A agregação e as consultas levaram 25,70 ms na referência e 52,64 ms na branch nessa repetição. O resultado da pesquisa variou entre as duas execuções.

Nas duas versões, a memória privada cresceu cerca de 127 MiB entre o primeiro e o último fechamento da execução de 100 ciclos. A origem desse crescimento exige medição por alocação. A diferença final de cerca de 2,4 MiB entre versões é pequena diante da variação entre amostras.

A gravação de uma cópia levou **970,25 ms**. O editor reabriu a cópia em **1.534,52 ms**, com os mesmos 1.967.901 tiles. Uma leitura independente dos nós OTBM confirmou hashes iguais dos conteúdos das 111.533 áreas de tiles, da seção de cidades e da seção de waypoints. Os XMLs de casas e spawns da cópia também tiveram os mesmos hashes SHA-256 dos originais.

Em um perfil portátil novo, configurei apenas a raiz do servidor. O editor encontrou o cliente em `world-vps/860`, registrou o caminho no perfil de teste e abriu o mapa com 1.967.901 tiles. O OTBM original, o DAT, o SPR, o OTFI, o OTB e o XML de itens foram conferidos por SHA-256 antes e depois das medições.

### Testes automatizados

Passaram **13 testes CTest em 17,28 s**. O conjunto cobre descoberta de workspace, manifesto de assets, preloader, Border Learning, paletas, revisão e geometria de chunks, inicialização, playtest, ciclo de vida do renderer, troca de sessões e clipboard entre clientes. O teste de troca de abas precisou dos dados portáteis do editor ao lado do executável de integração. A pesquisa sintética encontrou um Client ID de 32 bits entre 110.000 entradas em 34,84 ms. Essa medida cobre o filtro. A latência da interface, a renderização e a geração de miniaturas exigem uma medição separada.

`border_learning_tests` e `sprite_preloader_tests` também passaram com MSVC AddressSanitizer. O teste de paletas inclui uma faixa esparsa até `UINT32_MAX` no conjunto de integração de sessões.

## Trabalho pendente

- Atualizar DAT/SPR/OTB/XML em uma sessão já aberta com validação completa e troca transacional. A detecção atual informa alterações e dá suporte à validação em outra aba.
- Expandir a inferência de regras para paredes e junções, objetos compostos, portas e janelas, escadas e variações. O caminho novo chama o analisador existente para bordas e não grava regras automaticamente.
- Validar a interface com um workspace real acima de 100.000 itens, persistir um índice de busca em disco e medir o custo da classificação assíncrona. O índice atual vive na instância da paleta.
- Validar perfis Canary/Crystal com assets completos e medir os cenários de GPU/CPU interativos antes de afirmar ganho nessas áreas.

## Limpeza e artefatos locais

Foram removidos 2.214.605.314 bytes de intermediários no D: e 16.297.192 bytes da worktree temporária no C:. Após a limpeza, o D: tinha 255.098.109.952 bytes livres e o C: tinha 68.761.886.720 bytes livres. Os totais removidos são a soma dos tamanhos inventariados, independentemente da atividade concorrente em disco.

O executável Release x64 ficou em `D:\NexaMap-Audit-20261216\NexaMap Editor.exe` com 17.170.944 bytes e formato PE32+ verificado. A pasta `D:\NexaMap-Audit-20261216\evidence` tem 89.380 bytes de evidências finais, incluindo o CSV com os 200 ciclos, os logs dos testes e o inventário da limpeza. Os arquivos de mapa e de assets originais tiveram seus hashes conferidos novamente após a limpeza.
