#include <iostream>
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <algorithm>
#include <chrono>
#include <iomanip>
#include <sstream>

// ============================================================================
// ENUMERACIONES Y EXCEPCIONES
// ============================================================================

enum class TaskStatus {
    PENDING,
    IN_PROGRESS,
    COMPLETED,
    CANCELLED
};

// Excepción personalizada para el dominio de la aplicación
class TaskManagerException : public std::runtime_error {
public:
    explicit TaskManagerException(const std::string& message) 
        : std::runtime_error(message) {}
};

// ============================================================================
// UTILIDADES
// ============================================================================

class Utils {
public:
    static std::string statusToString(TaskStatus status) {
        switch (status) {
            case TaskStatus::PENDING:     return "PENDIENTE";
            case TaskStatus::IN_PROGRESS: return "EN PROGRESO";
            case TaskStatus::COMPLETED:   return "COMPLETADA";
            case TaskStatus::CANCELLED:   return "CANCELADA";
            default:                      return "DESCONOCIDO";
        }
    }

    static std::string getCurrentTimestamp() {
        auto now = std::chrono::system_clock::now();
        auto time_t_now = std::chrono::system_clock::to_time_t(now);
        std::stringstream ss;
        ss << std::put_time(std::localtime(&time_t_now), "%Y-%m-%d %H:%M:%S");
        return ss.str();
    }
};

// ============================================================================
// CLASE DE DOMINIO: TASK
// ============================================================================

class Task {
private:
    int id_;
    std::string title_;
    std::string description_;
    TaskStatus status_;
    std::string createdAt_;
    std::string updatedAt_;

public:
    Task(int id, std::string title, std::string description)
        : id_(id), 
          title_(std::move(title)), 
          description_(std::move(description)), 
          status_(TaskStatus::PENDING) 
    {
        createdAt_ = Utils::getCurrentTimestamp();
        updatedAt_ = createdAt_;
    }

    // Getters (const correctness)
    [[nodiscard]] int getId() const noexcept { return id_; }
    [[nodiscard]] const std::string& getTitle() const noexcept { return title_; }
    [[nodiscard]] const std::string& getDescription() const noexcept { return description_; }
    [[nodiscard]] TaskStatus getStatus() const noexcept { return status_; }
    [[nodiscard]] const std::string& getCreatedAt() const noexcept { return createdAt_; }

    // Setters con validación
    void setTitle(const std::string& title) {
        if (title.empty()) throw TaskManagerException("El título no puede estar vacío.");
        title_ = title;
        touch();
    }

    void setStatus(TaskStatus status) {
        status_ = status;
        touch();
    }

    void display() const {
        std::cout << "[ID: " << id_ << "] " 
                  << title_ << " | Estado: " << Utils::statusToString(status_) 
                  << " | Creado: " << createdAt_ << "\n";
    }

private:
    void touch() {
        updatedAt_ = Utils::getCurrentTimestamp();
    }
};

// ============================================================================
// INTERFAZ: I_TASK_REPOSITORY (Inversión de Dependencias)
// ============================================================================

class ITaskRepository {
public:
    virtual ~ITaskRepository() = default;
    virtual void add(std::unique_ptr<Task> task) = 0;
    virtual Task* findById(int id) = 0;
    virtual bool remove(int id) = 0;
    virtual std::vector<Task*> getAll() = 0;
};

// ============================================================================
// IMPLEMENTACIÓN THREAD-SAFE: CONCURRENT_TASK_REPOSITORY
// ============================================================================

class ConcurrentTaskRepository : public ITaskRepository {
private:
    std::unordered_map<int, std::unique_ptr<Task>> tasks_;
    mutable std::mutex mutex_; // Mutable para permitir bloqueo en métodos const

public:
    void add(std::unique_ptr<Task> task) override {
        if (!task) throw TaskManagerException("Intento de agregar una tarea nula.");
        
        std::lock_guard<std::mutex> lock(mutex_);
        int id = task->getId();
        if (tasks_.find(id) != tasks_.end()) {
            throw TaskManagerException("La tarea con ID " + std::to_string(id) + " ya existe.");
        }
        tasks_[id] = std::move(task);
    }

    Task* findById(int id) override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = tasks_.find(id);
        if (it == tasks_.end()) return nullptr;
        return it->second.get();
    }

    bool remove(int id) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return tasks_.erase(id) > 0;
    }

    std::vector<Task*> getAll() override {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<Task*> result;
        result.reserve(tasks_.size());
        for (auto& pair : tasks_) {
            result.push_back(pair.second.get());
        }
        return result;
    }
};

// ============================================================================
// SERVICIO: TASK_MANAGER (Lógica de Negocio)
// ============================================================================

class TaskManager {
private:
    std::unique_ptr<ITaskRepository> repository_;
    int nextId_;

public:
    // Inyección de dependencias por constructor
    explicit TaskManager(std::unique_ptr<ITaskRepository> repo)
        : repository_(std::move(repo)), nextId_(1) 
    {
        if (!repository_) throw TaskManagerException("Repositorio inválido.");
    }

    void createTask(const std::string& title, const std::string& description) {
        auto task = std::make_unique<Task>(nextId_++, title, description);
        repository_->add(std::move(task));
        std::cout << ">> Tarea creada exitosamente.\n";
    }

    void updateTaskStatus(int id, TaskStatus newStatus) {
        Task* task = repository_->findById(id);
        if (!task) {
            throw TaskManagerException("No se encontró la tarea con ID: " + std::to_string(id));
        }
        task->setStatus(newStatus);
        std::cout << ">> Estado de la tarea actualizado a: " << Utils::statusToString(newStatus) << "\n";
    }

    void deleteTask(int id) {
        if (!repository_->remove(id)) {
            throw TaskManagerException("No se pudo eliminar. Tarea no encontrada: " + std::to_string(id));
        }
        std::cout << ">> Tarea eliminada exitosamente.\n";
    }

    void listAllTasks() const {
        // Nota: En un escenario real, getAll() debería ser const en la interfaz.
        auto tasks = const_cast<TaskManager*>(this)->repository_->getAll();
        
        if (tasks.empty()) {
            std::cout << ">> No hay tareas registradas.\n";
            return;
        }

        std::cout << "\n--- LISTADO DE TAREAS ---\n";
        for (const auto& task : tasks) {
            task->display();
        }
        std::cout << "-------------------------\n\n";
    }

    void filterByStatus(TaskStatus status) const {
        auto tasks = const_cast<TaskManager*>(this)->repository_->getAll();
        std::cout << "\n--- FILTRO: " << Utils::statusToString(status) << " ---\n";
        
        bool found = false;
        for (const auto& task : tasks) {
            if (task->getStatus() == status) {
                task->display();
                found = true;
            }
        }
        if (!found) std::cout << "No se encontraron tareas con este estado.\n";
        std::cout << "-------------------------\n\n";
    }
};

// ============================================================================
// PUNTO DE ENTRADA
// ============================================================================

int main() {
    try {
        // 1. Configuración del sistema (Inyección de dependencias)
        auto repository = std::make_unique<ConcurrentTaskRepository>();
        TaskManager manager(std::move(repository));

        // 2. Simulación de operaciones
        std::cout << "Iniciando Sistema de Gestión de Tareas...\n\n";

        manager.createTask("Diseñar Arquitectura", "Crear diagramas UML del nuevo módulo.");
        manager.createTask("Implementar API REST", "Desarrollar endpoints para usuarios.");
        manager.createTask("Configurar CI/CD", "Integrar GitHub Actions para despliegues.");
        manager.createTask("Code Review", "Revisar pull requests del equipo.");

        manager.listAllTasks();

        // 3. Actualización de estados
        manager.updateTaskStatus(1, TaskStatus::IN_PROGRESS);
        manager.updateTaskStatus(3, TaskStatus::COMPLETED);
        manager.updateTaskStatus(4, TaskStatus::CANCELLED);

        // 4. Filtrado
        manager.filterByStatus(TaskStatus::IN_PROGRESS);
        manager.filterByStatus(TaskStatus::COMPLETED);

        // 5. Eliminación
        manager.deleteTask(2);
        manager.listAllTasks();

        // 6. Prueba de manejo de errores
        std::cout << "Probando manejo de errores (ID inexistente)...\n";
        manager.updateTaskStatus(999, TaskStatus::COMPLETED);

    } catch (const TaskManagerException& e) {
        std::cerr << "[ERROR DE NEGOCIO] " << e.what() << '\n';
        return EXIT_FAILURE;
    } catch (const std::exception& e) {
        std::cerr << "[ERROR CRÍTICO DEL SISTEMA] " << e.what() << '\n';
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "[ERROR DESCONOCIDO] Ha ocurrido un fallo inesperado.\n";
        return EXIT_FAILURE;
    }

    std::cout << "Sistema finalizado correctamente.\n";
    return EXIT_SUCCESS;
}