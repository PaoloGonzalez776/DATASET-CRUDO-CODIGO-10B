<div align="center">
  <img src="assets/blackdarck-logo.png" alt="Logotipo de BLACKDARCK" width="560" />

  # BLACKDARCK — Multilingual Programming Code Dataset

  **Corpus de código fuente multilenguaje preparado para pipelines de tokenización y entrenamiento de modelos de programación.**

  <p>
    <strong>Formato recomendado:</strong> JSONL · UTF-8 · Source-first<br />
    <strong>Uso:</strong> investigación, análisis de código y preparación de corpus para modelos de lenguaje
  </p>
</div>

---

## 1. Descripción

**BLACKDARCK Programming Dataset** es un dataset de código fuente de distintos lenguajes de programación, organizado para su ingestión, limpieza, segmentación y posterior tokenización. Está pensado como una base de datos de código reutilizable en flujos de trabajo de investigación y desarrollo de modelos capaces de procesar, analizar y generar código.

El corpus conserva el código fuente original como dato principal. La tokenización se realiza como una etapa explícita del pipeline, de modo que los mismos registros puedan procesarse con distintos tokenizadores —por ejemplo, tokenizadores subword basados en BPE, Unigram o SentencePiece— sin perder la fuente original ni quedar atados a un único vocabulario.

> **Importante:** “Listo para tokenizar” significa que los registros se estructuran y preparan para alimentar un tokenizador. Los `token_ids` dependen del tokenizador y de su versión; no son universales ni deben mezclarse entre vocabularios diferentes.

## 2. Objetivos del dataset

- Reunir muestras de código fuente de múltiples lenguajes y ecosistemas.
- Mantener la trazabilidad de cada muestra mediante identificadores y metadatos de procedencia.
- Facilitar la limpieza, deduplicación y segmentación reproducible del corpus.
- Conservar información estructural útil para tokenización y análisis: lenguaje, archivo de origen, límites de muestra y, cuando esté disponible, símbolos o contexto.
- Permitir la generación controlada de particiones `train`, `validation` y `test`.
- Separar los datos originales de las representaciones derivadas, como tokens, secuencias de IDs o árboles sintácticos.

## 3. Lenguajes y cobertura

El dataset está destinado a contener código de distintos lenguajes de programación. La detección de lenguaje debe registrarse por muestra y validarse con una combinación de extensión de archivo, heurísticas de contenido y, cuando corresponda, análisis sintáctico.

La cobertura concreta de lenguajes y sus cantidades debe publicarse a partir de un manifiesto generado sobre la versión real del corpus; no debe inferirse únicamente por las extensiones presentes. Un mismo repositorio puede incluir código fuente, configuración, documentación y archivos generados, que conviene clasificar por separado.

## 4. Flujo técnico de preparación

Un pipeline reproducible puede organizarse en las siguientes etapas:

1. **Ingesta:** incorporar archivos o fragmentos y registrar origen, ruta, revisión y licencia cuando esos datos estén disponibles.
2. **Identificación:** determinar el lenguaje y el tipo de archivo. Los casos ambiguos deben marcarse para revisión, no clasificarse silenciosamente.
3. **Validación de codificación:** convertir texto válido a UTF-8 y registrar errores de decodificación. No reemplazar bytes inválidos sin dejar constancia.
4. **Normalización no destructiva:** normalizar finales de línea y formato de almacenamiento, conservando indentación, comentarios, literales, nombres de identificadores y estructura sintáctica. Evitar transformaciones que cambien la semántica.
5. **Filtrado:** retirar archivos vacíos, binarios, artefactos de compilación, dependencias vendorizadas o contenido generado cuando no formen parte del objetivo del corpus. Conservar el motivo de exclusión en los logs del proceso.
6. **Segmentación:** dividir por archivo, módulo, clase o función según el objetivo. Cuando se creen fragmentos, conservar límites y contexto para no cortar estructuras sintácticas de forma arbitraria.
7. **Deduplicación:** detectar duplicados exactos mediante hash criptográfico y, opcionalmente, duplicados aproximados con técnicas como MinHash o SimHash. Aplicar la deduplicación antes de dividir el corpus.
8. **Particionado:** crear `train`, `validation` y `test` agrupando por repositorio o proyecto cuando sea posible, para reducir la fuga de código casi idéntico entre particiones.
9. **Tokenización:** ejecutar un tokenizador compatible con el objetivo del experimento y guardar su nombre, versión, configuración y vocabulario asociado.
10. **Auditoría:** generar estadísticas por lenguaje, fuente, partición, longitud, duplicación y estado de validación.

## 5. Estructura de almacenamiento recomendada

```text
BLACKDARCK-CODE-DATASET/
├── README.md
├── assets/
│   └── blackdarck-logo.png
├── data/
│   ├── raw/                 # Código original, sin transformaciones destructivas
│   ├── processed/           # Registros validados y normalizados
│   └── tokenized/           # Salidas específicas de cada tokenizador
├── manifests/
│   ├── languages.json       # Conteos por lenguaje y versión
│   ├── sources.json         # Procedencia y licencias conocidas
│   └── dataset-card.json    # Versión, configuración y estadísticas
├── splits/
│   ├── train.jsonl
│   ├── validation.jsonl
│   └── test.jsonl
└── reports/
    ├── quality.json
    └── deduplication.json
```

Esta es una estructura de referencia. Los directorios de datos y reportes deben incorporarse cuando existan los archivos correspondientes; el README no implica que esos artefactos ya estén incluidos en este paquete.

## 6. Esquema de registro recomendado

Para facilitar el procesamiento por streaming, se recomienda **JSON Lines (`.jsonl`)**: un objeto JSON independiente por línea. Un registro base puede adoptar este esquema:

```json
{
  "record_id": "bdc_00000001",
  "language": "python",
  "content_type": "source_code",
  "source_code": "def add(a, b):\\n    return a + b\\n",
  "source": {
    "repository": "owner/project",
    "revision": "<commit-sha>",
    "path": "src/math_utils.py",
    "origin_url": "<source-url>"
  },
  "license": {
    "spdx_id": "<SPDX-ID-or-UNKNOWN>",
    "evidence": "<license-file-or-source-record>"
  },
  "split": "train",
  "integrity": {
    "sha256": "<sha256-of-normalized-source>",
    "encoding": "utf-8"
  },
  "metadata": {
    "start_line": 1,
    "end_line": 2,
    "is_generated": false,
    "parse_status": "not_checked"
  }
}
```

Los valores entre `<...>` son marcadores de posición y deben sustituirse por datos verificados. Si una propiedad no está disponible, es preferible usar `null` o eliminar el campo según el contrato del esquema, en lugar de inventar su valor.

### Campos clave

| Campo | Descripción |
|---|---|
| `record_id` | Identificador estable y único de la muestra. |
| `language` | Lenguaje detectado o validado. |
| `content_type` | Clasificación: código fuente, configuración, documentación, etc. |
| `source_code` | Texto fuente que se entregará al tokenizador. |
| `source` | Procedencia: repositorio, revisión, ruta y URL disponible. |
| `license` | Licencia declarada y evidencia utilizada para identificarla. |
| `split` | Partición del dataset: `train`, `validation` o `test`. |
| `integrity.sha256` | Hash para integridad y detección de duplicados exactos. |
| `metadata` | Información adicional de líneas, generación y validación. |

## 7. Preparación para tokenización

El campo `source_code` debe ser la entrada de texto del tokenizador. Para tareas sensibles a la sintaxis, es recomendable añadir una etapa de análisis léxico o sintáctico por lenguaje antes de aplicar un tokenizador subword.

Una representación de tokens derivada puede almacenarse separadamente, por ejemplo:

```json
{
  "record_id": "bdc_00000001",
  "tokenizer": {
    "name": "<tokenizer-name>",
    "version": "<tokenizer-version>",
    "vocabulary_id": "<vocabulary-hash>"
  },
  "tokens": ["def", "add", "(", "a", ",", "b", ")", ":"],
  "token_ids": [101, 245, 32, 17, 9, 246, 33, 58]
}
```

Los ejemplos anteriores ilustran el contrato de datos; los tokens e IDs reales deben producirse ejecutando el tokenizador seleccionado. Para reproducibilidad, registrar también tamaño máximo de secuencia, estrategia de truncamiento, política de padding, tratamiento de tokens especiales y versión del preprocesador.

### Consideraciones específicas del código

- No eliminar comentarios o docstrings de manera global: pueden contener documentación relevante para tareas de programación.
- No modificar literales de cadenas, números, rutas ni identificadores durante la normalización básica.
- Preservar espacios e indentación cuando el lenguaje les atribuya significado.
- Mantener offsets de caracteres o bytes si se necesitan alineaciones entre código y tokens.
- Evitar concatenar fragmentos de archivos diferentes sin separadores y metadatos explícitos.
- Tratar archivos de configuración y lenguajes de marcado como categorías distintas del código fuente, salvo que el objetivo indique lo contrario.

## 8. Calidad, deduplicación y prevención de fuga de datos

Como mínimo, una versión publicable debería reportar:

- Número de registros y tamaño total en bytes.
- Distribución por lenguaje, extensión y tipo de contenido.
- Longitud por registro en bytes, caracteres y tokens —indicando el tokenizador usado—.
- Registros inválidos, vacíos, truncados o con lenguaje ambiguo.
- Duplicados exactos y aproximados, junto con el método y umbral utilizados.
- Distribución por partición y posibles solapamientos entre proyectos.
- Archivos excluidos y motivos de exclusión.

La partición debe realizarse después de agrupar duplicados y, preferentemente, a nivel de repositorio o proyecto. Separar fragmentos casi idénticos de un mismo proyecto entre entrenamiento y evaluación puede producir métricas artificialmente elevadas por contaminación del conjunto de prueba.

## 9. Licencias, procedencia y seguridad

La presencia de código en un repositorio público no significa que esté libre de restricciones. Cada fuente debe conservar su procedencia y la información de licencia disponible. Antes de redistribuir o utilizar el corpus, se deben revisar las condiciones de cada licencia y las obligaciones aplicables.

También es recomendable ejecutar controles para detectar secretos, credenciales, claves privadas, datos personales y contenido no deseado. Los hallazgos deben gestionarse con una política documentada de exclusión o saneamiento; no se deben publicar credenciales reales en los registros ni en los reportes.

## 10. Versionado y reproducibilidad

Cada publicación del dataset debería incluir:

- Identificador de versión del corpus.
- Fecha de construcción y versión del pipeline.
- Manifiesto de fuentes y estado de licencias.
- Configuración y semilla de los procesos aleatorios.
- Algoritmos y parámetros de deduplicación.
- Reglas de segmentación y normalización.
- Hashes de archivos o shards publicados.
- Identificación exacta del tokenizador para cualquier salida tokenizada.

Se recomienda no sobrescribir versiones publicadas: una modificación del corpus, de las reglas de limpieza o de la segmentación debe producir una nueva versión identificable.

## 11. Estado del proyecto

Este README define la descripción técnica y el contrato recomendado para el dataset BLACKDARCK. Las métricas reales —cantidad de registros, lenguajes, tamaño, fuentes y distribución de particiones— deben generarse y añadirse al publicar cada versión del corpus. No se incluyen cifras estimadas como si fueran resultados medidos.

## 12. Identidad

**BLACKDARCK**  
*IA libre para todos*

Dataset de código fuente multilenguaje, preparado para procesos reproducibles de ingesta, validación, tokenización y evaluación.
