// ============================================================================
// ARCHIVO: simulador.ts
// OBJETIVO: Aprender TypeScript desde la sintaxis básica hasta patrones
// avanzados mediante un sistema complejo y coherente: un simulador de
// proyectos con tareas, recursos, dependencias y ejecución asíncrona.
//
// CÓMO EJECUTARLO:
//   1) npm init -y
//   2) npm install -D typescript ts-node @types/node
//   3) npx ts-node simulador.ts
//   4) O compilar: npx tsc simulador.ts --target ES2020 --module commonjs
//
// REQUISITOS DEL TSCONFIG RECOMENDADO:
//   { "compilerOptions": { "strict": true, "target": "ES2020",
//     "module": "commonjs", "experimentalDecorators": true } }
// ============================================================================

// ============================================================================
// SECCIÓN 1: TIPOS BÁSICOS Y VARIABLES
// ============================================================================

// 'let' = variable mutable, 'const' = constante (preferida por defecto).
let nombreProyecto: string = "Apolo";       // string
const versionSimulador: number = 1.0;        // number (no hay int/float)
const activo: boolean = true;                // boolean
let sinTipoInicial: unknown;                 // 'unknown' es seguro; hay que narrowing

// 'any' desactiva el chequeo de tipos. EVÍTALO salvo en migraciones.
let legado: any = "no recomendado";

// Inferencia: TypeScript deduce el tipo si inicializas.
const gravedad = 9.81; // deduce 'number'

// Arrays tipados
const etiquetas: string[] = ["urgente", "backend", "crítico"];
const matriz: number[][] = [[1, 2], [3, 4]];

// Tuplas: array con longitud y tipos fijos
const coordenada: [number, number] = [19.43, -99.13]; // lat, lng
const respuestaAPI: [string, number] = ["OK", 200];

// Literales: un tipo con valores específicos
type EstadoTarea = "pendiente" | "en_progreso" | "completada" | "bloqueada";

// ============================================================================
// SECCIÓN 2: INTERFACES Y TYPES
// ============================================================================

// 'interface' describe la forma de un objeto. Se puede extender.
interface Recurso {
  id: string;
  nombre: string;
  habilidad: string;        // p. ej. "frontend", "backend", "devops"
  costoPorHora: number;
  disponible: boolean;
}

// Extensión de interfaz
interface RecursoSenior extends Recurso {
  aniosExperiencia: number;
  mentoriza?: boolean;      // '?' = propiedad opcional
}

// 'type' también describe formas, pero es más flexible (uniones, intersecciones).
type Prioridad = 1 | 2 | 3 | 4 | 5; // solo estos valores numéricos

type Identificador = string | number; // unión

// Intersección: combina dos tipos
type TareaConAuditoria = Tarea & {
  creadaEn: Date;
  creadaPor: string;
};

// ============================================================================
// SECCIÓN 3: ENUMS (para valores relacionados con nombre)
// ============================================================================

// Enum numérico (auto-incremental)
enum NivelLog {
  INFO,     // 0
  WARN,     // 1
  ERROR,    // 2
}

// Enum string (más legible, preferido en APIs)
enum TipoEvento {
  Inicio = "INICIO",
  Fin = "FIN",
  Bloqueo = "BLOQUEO",
  RecursoAsignado = "RECURSO_ASIGNADO",
}

// ============================================================================
// SECCIÓN 4: FUNCIONES
// ============================================================================

// Función con tipos explícitos
function calcularCosto(recurso: Recurso, horas: number): number {
  return recurso.costoPorHora * horas;
}

// Parámetros opcionales y por defecto
function crearLog(
  mensaje: string,
  nivel: NivelLog = NivelLog.INFO,
  etiqueta?: string
): string {
  const prefijo = etiqueta ? `[${etiqueta}]` : "";
  return `${prefijo} ${NivelLog[nivel]}: ${mensaje}`;
}

// Función flecha (arrow function) y genérica
const identidad = <T>(valor: T): T => valor;

// Sobrecarga de funciones (firmas múltiples)
function convertirId(id: string): number;
function convertirId(id: number): string;
function convertirId(id: Identificador): Identificador {
  return typeof id === "string" ? parseInt(id, 10) : id.toString();
}

// ============================================================================
// SECCIÓN 5: CLASES, HERENCIA, MIEMBROS
// ============================================================================

// Clase base
class Entidad {
  // Modificadores: public (defecto), private, protected, readonly
  public readonly id: string;
  protected creadaEn: Date;

  constructor(id: string) {
    this.id = id;
    this.creadaEn = new Date();
  }

  // Método que puede sobrescribirse
  describir(): string {
    return `Entidad ${this.id}`;
  }
}

// Interfaz de tarea (definida antes para usarla en la clase)
interface Tarea {
  id: string;
  titulo: string;
  estado: EstadoTarea;
  prioridad: Prioridad;
  horasEstimadas: number;
  habilidadRequerida: string;
  dependencias: string[]; // ids de otras tareas
}

// Clase que implementa una interfaz y hereda de Entidad
class TareaImpl extends Entidad implements Tarea {
  // Campos con "declaración abreviada" en constructor (public/private)
  public titulo: string;
  public estado: EstadoTarea = "pendiente";
  public prioridad: Prioridad;
  public horasEstimadas: number;
  public habilidadRequerida: string;
  public dependencias: string[];

  constructor(
    id: string,
    titulo: string,
    prioridad: Prioridad,
    horasEstimadas: number,
    habilidadRequerida: string,
    dependencias: string[] = []
  ) {
    super(id); // llamar al constructor padre
    this.titulo = titulo;
    this.prioridad = prioridad;
    this.horasEstimadas = horasEstimadas;
    this.habilidadRequerida = habilidadRequerida;
    this.dependencias = dependencias;
  }

  // Sobrescribir método
  override describir(): string {
    return `Tarea[${this.id}] "${this.titulo}" (${this.estado})`;
  }

  // Método que cambia estado con validación
  cambiarEstado(nuevo: EstadoTarea): void {
    if (this.estado === "completada" && nuevo !== "completada") {
      throw new Error(`No se puede reabrir la tarea ${this.id}`);
    }
    this.estado = nuevo;
  }
}

// ============================================================================
// SECCIÓN 6: GENERICS
// ============================================================================

// Caja genérica: almacena cualquier tipo
class Caja<T> {
  private contenido: T;
  constructor(valor: T) {
    this.contenido = valor;
  }
  obtener(): T {
    return this.contenido;
  }
}

// Restricción de genérico: T debe tener 'id: string'
interface ConId {
  id: string;
}

class Repositorio<T extends ConId> {
  private items = new Map<string, T>();

  agregar(item: T): void {
    if (this.items.has(item.id)) {
      throw new Error(`Ya existe un elemento con id ${item.id}`);
    }
    this.items.set(item.id, item);
  }

  obtener(id: string): T | undefined {
    return this.items.get(id);
  }

  listar(): T[] {
    return Array.from(this.items.values());
  }

  filtrar(predicado: (item: T) => boolean): T[] {
    return this.listar().filter(predicado);
  }
}

// ============================================================================
// SECCIÓN 7: UTILITY TYPES
// ============================================================================

// Partial<T>: todas las props opcionales
type TareaParcial = Partial<Tarea>;

// Pick<T, K>: solo las props indicadas
type ResumenTarea = Pick<Tarea, "id" | "titulo" | "estado">;

// Omit<T, K>: quita props
type TareaSinDependencias = Omit<Tarea, "dependencias">;

// Readonly<T>: inmutable
type TareaInmutable = Readonly<Tarea>;

// Record<K, V>: mapa tipado
type MapaDePrioridades = Record<Prioridad, string>;

const etiquetasPrioridad: MapaDePrioridades = {
  1: "muy alta",
  2: "alta",
  3: "media",
  4: "baja",
  5: "muy baja",
};

// ============================================================================
// SECCIÓN 8: TYPE GUARDS Y NARROWING
// ============================================================================

// Guard de tipo personalizado: devuelve un "type predicate"
function esRecursoSenior(r: Recurso): r is RecursoSenior {
  return "aniosExperiencia" in r;
}

// Narrowing con 'typeof'
function procesarId(id: Identificador): string {
  if (typeof id === "string") {
    return id.toUpperCase();
  }
  return id.toFixed(0);
}

// Narrowing con 'in'
function tieneMentor(r: Recurso): boolean {
  return "mentoriza" in r && r.mentoriza === true;
}

// ============================================================================
// SECCIÓN 9: DECORADORES (básicos, experimental)
// ============================================================================

// Decorador de método: mide tiempo de ejecución
function medirTiempo(
  _target: unknown,
  _propertyKey: string,
  descriptor: PropertyDescriptor
): PropertyDescriptor {
  const original = descriptor.value as (...args: unknown[]) => unknown;
  descriptor.value = function (...args: unknown[]) {
    const inicio = Date.now();
    const resultado = original.apply(this, args);
    console.log(`⏱️  ${_propertyKey} tardó ${Date.now() - inicio}ms`);
    return resultado;
  };
  return descriptor;
}

// ============================================================================
// SECCIÓN 10: CLASE PRINCIPAL DEL SIMULADOR (combina todo)
// ============================================================================

class Simulador {
  private tareas = new Repositorio<TareaImpl>();
  private recursos = new Repositorio<Recurso>();
  private asignaciones = new Map<string, string>(); // tareaId -> recursoId
  private log: string[] = [];

  constructor(private readonly nombre: string) {}

  // Método decorado
  @medirTiempo
  agregarTarea(tarea: TareaImpl): void {
    this.tareas.agregar(tarea);
    this.registrar(`Tarea "${tarea.titulo}" agregada`);
  }

  agregarRecurso(recurso: Recurso): void {
    this.recursos.agregar(recurso);
    this.registrar(`Recurso "${recurso.nombre}" agregado`);
  }

  // Lógica de bloqueo: revisa dependencias
  private estanListasDependencias(tarea: TareaImpl): boolean {
    return tarea.dependencias.every((depId) => {
      const dep = this.tareas.obtener(depId);
      return dep && dep.estado === "completada";
    });
  }

  // Encuentra recurso disponible con la habilidad requerida
  private asignarRecurso(tarea: TareaImpl): Recurso | undefined {
    if (this.asignaciones.has(tarea.id)) {
      return this.recursos.obtener(this.asignaciones.get(tarea.id)!);
    }
    const candidato = this.recursos.filtrar(
      (r) => r.habilidad === tarea.habilidadRequerida && r.disponible
    )[0];
    if (candidato) {
      candidato.disponible = false;
      this.asignaciones.set(tarea.id, candidato.id);
      this.registrar(
        `Recurso "${candidato.nombre}" asignado a "${tarea.titulo}"`
      );
    }
    return candidato;
  }

  private liberarRecurso(tarea: TareaImpl): void {
    const recursoId = this.asignaciones.get(tarea.id);
    if (!recursoId) return;
    const recurso = this.recursos.obtener(recursoId);
    if (recurso) {
      recurso.disponible = true;
      this.registrar(`Recurso "${recurso.nombre}" liberado`);
    }
    this.asignaciones.delete(tarea.id);
  }

  private registrar(mensaje: string): void {
    const hora = new Date().toLocaleTimeString();
    this.log.push(`[${hora}] ${mensaje}`);
  }

  // Ejecución asíncrona: simula tiempo de trabajo
  private async ejecutarTarea(tarea: TareaImpl): Promise<void> {
    const recurso = this.asignarRecurso(tarea);
    if (!recurso) {
      tarea.cambiarEstado("bloqueada");
      this.registrar(`⚠️  Tarea "${tarea.titulo}" bloqueada: sin recurso`);
      return;
    }

    tarea.cambiarEstado("en_progreso");
    this.registrar(`▶️  Ejecutando "${tarea.titulo}"`);

    // Simular trabajo: 1 segundo = 1 hora estimada (para ver rápido)
    await new Promise((resolve) =>
      setTimeout(resolve, Math.min(tarea.horasEstimadas * 100, 500))
    );

    tarea.cambiarEstado("completada");
    this.liberarRecurso(tarea);
    this.registrar(`✅ Tarea "${tarea.titulo}" completada`);
  }

  // Motor principal: ejecuta tareas respetando dependencias
  async ejecutar(): Promise<void> {
    console.log(`\n🚀 Iniciando simulación: ${this.nombre}\n`);

    let progreso = true;
    while (progreso) {
      progreso = false;

      // Ejecuta en paralelo las tareas listas
      const pendientes = this.tareas
        .filtrar((t) => t.estado === "pendiente")
        .filter((t) => this.estanListasDependencias(t));

      if (pendientes.length === 0) break;

      progreso = true;
      // Promise.all = paralelismo controlado
      await Promise.all(pendientes.map((t) => this.ejecutarTarea(t)));

      // Reintentar bloqueadas que ahora puedan avanzar
      const bloqueadas = this.tareas.filtrar((t) => t.estado === "bloqueada");
      for (const b of bloqueadas) {
        if (this.estanListasDependencias(b)) {
          b.cambiarEstado("pendiente");
        }
      }
    }

    this.mostrarReporte();
  }

  mostrarReporte(): void {
    console.log("\n" + "=".repeat(60));
    console.log(`📊 REPORTE FINAL: ${this.nombre}`);
    console.log("=".repeat(60));

    const total = this.tareas.listar().length;
    const completadas = this.tareas.filtrar(
      (t) => t.estado === "completada"
    ).length;
    const bloqueadas = this.tareas.filtrar(
      (t) => t.estado === "bloqueada"
    ).length;

    console.log(`Total tareas      : ${total}`);
    console.log(`Completadas       : ${completadas}`);
    console.log(`Bloqueadas        : ${bloqueadas}`);
    console.log(`Versión simulador : ${versionSimulador}`);
    console.log("\n📝 Log de eventos:");
    this.log.forEach((l) => console.log("  " + l));
  }
}

// ============================================================================
// SECCIÓN 11: PUNTO DE ENTRADA (main)
// ============================================================================

async function main(): Promise<void> {
  // 1) Crear simulador
  const sim = new Simulador("Migración a la Nube");

  // 2) Crear recursos
  const recursos: Recurso[] = [
    {
      id: "r1",
      nombre: "Ana",
      habilidad: "backend",
      costoPorHora: 50,
      disponible: true,
    },
    {
      id: "r2",
      nombre: "Luis",
      habilidad: "frontend",
      costoPorHora: 45,
      disponible: true,
    },
    {
      id: "r3",
      nombre: "Sofía",
      habilidad: "devops",
      costoPorHora: 60,
      disponible: true,
    },
  ];

  // Narrowing + guard
  const senior: RecursoSenior = {
    id: "r4",
    nombre: "Carlos",
    habilidad: "backend",
    costoPorHora: 80,
    disponible: true,
    aniosExperiencia: 10,
    mentoriza: true,
  };

  [...recursos, senior].forEach((r) => {
    sim.agregarRecurso(r);
    if (esRecursoSenior(r)) {
      console.log(
        `👴 Recurso senior detectado: ${r.nombre} (${r.aniosExperiencia} años)`
      );
    }
  });

  // 3) Crear tareas
  const t1 = new TareaImpl("t1", "Diseñar arquitectura", 1, 4, "devops");
  const t2 = new TareaImpl("t2", "API de usuarios", 2, 6, "backend", ["t1"]);
  const t3 = new TareaImpl("t3", "Dashboard", 3, 5, "frontend", ["t2"]);
  const t4 = new TareaImpl("t4", "Migrar base de datos", 1, 3, "devops", ["t1"]);
  const t5 = new TareaImpl("t5", "Documentar", 5, 2, "backend", ["t3", "t4"]);

  [t1, t2, t3, t4, t5].forEach((t) => sim.agregarTarea(t));

  // 4) Demostración de utility types
  const resumen: ResumenTarea = {
    id: t1.id,
    titulo: t1.titulo,
    estado: t1.estado,
  };
  console.log(`\nResumen: ${JSON.stringify(resumen)}`);

  const parcial: TareaParcial = { titulo: "Modificado" };
  console.log(`Parcial: ${JSON.stringify(parcial)}`);

  // 5) Demostración de genéricos
  const caja = new Caja<string>("hola genéricos");
  console.log(`Caja contiene: ${caja.obtener()}`);

  // 6) Ejecutar simulación (asíncrono)
  await sim.ejecutar();

  // 7) Demostración de enum y switch
  const tipo: TipoEvento = TipoEvento.Fin;
  switch (tipo) {
    case TipoEvento.Inicio:
      console.log("Inicio");
      break;
    case TipoEvento.Fin:
      console.log("\n🏁 Simulación finalizada.");
      break;
    default:
      console.log("Otro evento");
  }
}

// Invocar main y manejar errores de promesa
main().catch((err: unknown) => {
  console.error("❌ Error en simulación:", err);
  process.exit(1);
});