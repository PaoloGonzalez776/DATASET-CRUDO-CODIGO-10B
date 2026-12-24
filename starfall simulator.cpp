#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <utility>

namespace starfall {

constexpr int MAX_HULL = 100;
constexpr int MAX_SHIELD = 100;
constexpr int MAX_FUEL = 100;
constexpr int MAP_LIMIT = 20;
constexpr const char* SAVE_FILE = "starfall_save.dat";

struct Position {
    int x{0};
    int y{0};

    bool operator<(const Position& other) const noexcept {
        return x == other.x ? y < other.y : x < other.x;
    }
    bool operator==(const Position& other) const noexcept {
        return x == other.x && y == other.y;
    }
};

enum class SectorType { Unknown, Asteroid, Planet, Nebula, Derelict, Empty };

struct Sector {
    SectorType type{SectorType::Unknown};
    int richness{0};
    bool visited{false};
    bool scanned{false};
    bool depleted{false};
    bool explored{false};
};

struct GameState {
    std::string captain{"Comandante"};
    std::uint32_t worldSeed{0};
    int day{1};
    int credits{120};
    int fuel{65};
    int hull{100};
    int shield{75};
    int minerals{0};
    int researchData{0};
    Position position{};
    std::map<Position, Sector> sectors;
    bool missionCompleted{false};
};

class Random {
public:
    explicit Random(std::uint32_t seed) : engine_(seed) {}

    int between(int low, int high) {
        std::uniform_int_distribution<int> distribution(low, high);
        return distribution(engine_);
    }

    bool chance(int percent) {
        return between(1, 100) <= percent;
    }

private:
    std::mt19937 engine_;
};

std::string sectorName(SectorType type) {
    switch (type) {
        case SectorType::Asteroid: return "Cinturon de asteroides";
        case SectorType::Planet: return "Planeta habitable";
        case SectorType::Nebula: return "Nebulosa";
        case SectorType::Derelict: return "Nave abandonada";
        case SectorType::Empty: return "Espacio profundo";
        default: return "Desconocido";
    }
}

std::string sectorCode(SectorType type) {
    switch (type) {
        case SectorType::Asteroid: return "ASTEROID";
        case SectorType::Planet: return "PLANET";
        case SectorType::Nebula: return "NEBULA";
        case SectorType::Derelict: return "DERELICT";
        case SectorType::Empty: return "EMPTY";
        default: return "UNKNOWN";
    }
}

bool parseSectorCode(const std::string& code, SectorType& type) {
    if (code == "ASTEROID") type = SectorType::Asteroid;
    else if (code == "PLANET") type = SectorType::Planet;
    else if (code == "NEBULA") type = SectorType::Nebula;
    else if (code == "DERELICT") type = SectorType::Derelict;
    else if (code == "EMPTY") type = SectorType::Empty;
    else return false;
    return true;
}

class StarfallGame {
public:
    StarfallGame() {
        std::random_device device;
        state_.worldSeed = (static_cast<std::uint32_t>(device()) << 16U) ^
                           static_cast<std::uint32_t>(device());
        Sector base;
        base.type = SectorType::Planet;
        base.richness = 0;
        base.visited = true;
        base.scanned = true;
        base.explored = true;
        state_.sectors[state_.position] = base;
    }

    void run() {
        printIntro();
        state_.captain = readCaptainName();
        bool running = true;
        while (running) {
            printMenu();
            const int choice = readInt("Selecciona una opcion: ", 0, 10);
            switch (choice) {
                case 1: showStatus(); break;
                case 2: scanSector(); break;
                case 3: travel(); break;
                case 4: mineResources(); break;
                case 5: exploreSector(); break;
                case 6: refuel(); break;
                case 7: repairShip(); break;
                case 8: tradeAtBase(); break;
                case 9: saveGame(); break;
                case 10: loadGame(); break;
                case 0:
                    std::cout << "\nCerrando el registro de vuelo. Buen viaje, "
                              << state_.captain << ".\n";
                    running = false;
                    break;
            }
            if (running) pauseForInput();
        }
    }

private:
    GameState state_;

    static std::string readCaptainName() {
        std::string name;
        std::cout << "Nombre del comandante [Comandante]: ";
        std::getline(std::cin, name);
        if (name.empty()) name = "Comandante";
        if (name.size() > 40) name.resize(40);
        return name;
    }

    static int readInt(const std::string& prompt, int minValue, int maxValue) {
        while (true) {
            std::cout << prompt;
            std::string line;
            if (!std::getline(std::cin, line)) return minValue;
            std::stringstream parser(line);
            int value = 0;
            char extra = '\0';
            if ((parser >> value) && !(parser >> extra) &&
                value >= minValue && value <= maxValue) {
                return value;
            }
            std::cout << "Entrada no valida. Ingresa un numero entre "
                      << minValue << " y " << maxValue << ".\n";
        }
    }

    static void pauseForInput() {
        std::cout << "\nPresiona ENTER para continuar...";
        std::string ignored;
        std::getline(std::cin, ignored);
    }

    static void printIntro() {
        std::cout << R"(
===============================================================
   S T A R F A L L  //  EXPEDICION AL ESPACIO PROFUNDO
===============================================================
  Una aventura de exploracion espacial para consola.
  Explora sectores, recolecta minerales y recupera datos perdidos.
===============================================================
)";
    }

    static void printMenu() {
        std::cout << "\n--------------------- CENTRO DE MANDO ---------------------\n"
                  << "  1. Estado de la nave y mision\n"
                  << "  2. Escanear sector actual\n"
                  << "  3. Viajar a un sector adyacente\n"
                  << "  4. Extraer minerales\n"
                  << "  5. Explorar planeta o nave abandonada\n"
                  << "  6. Reabastecer combustible\n"
                  << "  7. Reparar nave\n"
                  << "  8. Comercio (solo en la base)\n"
                  << "  9. Guardar partida\n"
                  << " 10. Cargar partida\n"
                  << "  0. Salir\n"
                  << "-----------------------------------------------------------\n";
    }

    Sector& currentSector() {
        return state_.sectors[state_.position];
    }

    Sector& sectorAt(Position position) {
        auto found = state_.sectors.find(position);
        if (found != state_.sectors.end()) return found->second;

        const std::uint32_t mixedSeed = state_.worldSeed ^
            (static_cast<std::uint32_t>(position.x + 4096) * 0x9E3779B1U) ^
            (static_cast<std::uint32_t>(position.y + 4096) * 0x85EBCA77U);
        Random random(mixedSeed);
        Sector sector;
        const int roll = random.between(1, 100);
        if (roll <= 34) sector.type = SectorType::Asteroid;
        else if (roll <= 55) sector.type = SectorType::Planet;
        else if (roll <= 72) sector.type = SectorType::Nebula;
        else if (roll <= 86) sector.type = SectorType::Derelict;
        else sector.type = SectorType::Empty;
        sector.richness = random.between(3, 9);
        return state_.sectors.emplace(position, sector).first->second;
    }

    void showStatus() const {
        std::cout << "\n======================= INFORME =======================\n"
                  << "Comandante: " << state_.captain << "\n"
                  << "Dia de expedicion: " << state_.day << "\n"
                  << "Coordenadas: [" << state_.position.x << ", "
                  << state_.position.y << "]\n"
                  << "Creditos: " << state_.credits << " cr\n"
                  << "Combustible: " << state_.fuel << "/" << MAX_FUEL << "\n"
                  << "Integridad del casco: " << state_.hull << "%\n"
                  << "Escudos: " << state_.shield << "%\n"
                  << "Minerales: " << state_.minerals << " unidades\n"
                  << "Datos cientificos: " << state_.researchData << " unidades\n"
                  << "Sectores registrados: " << state_.sectors.size() << "\n"
                  << "Sector actual: " << sectorName(currentSectorType()) << "\n"
                  << "\nMISION PRINCIPAL\n"
                  << "  Recolectar 15 minerales y 3 datos cientificos.\n"
                  << "  Regresar a la base [0, 0] para completar el informe.\n"
                  << "Estado: " << (state_.missionCompleted ? "COMPLETADA" : "EN CURSO")
                  << "\n========================================================\n";
    }

    SectorType currentSectorType() const {
        const auto found = state_.sectors.find(state_.position);
        return found == state_.sectors.end() ? SectorType::Unknown : found->second.type;
    }

    void scanSector() {
        Sector& sector = currentSector();
        if (sector.scanned) {
            std::cout << "\nEl sector ya fue escaneado: " << sectorName(sector.type) << ".\n";
            if (sector.type == SectorType::Asteroid && !sector.depleted)
                std::cout << "Lectura mineral estimada: " << sector.richness << " unidades.\n";
            return;
        }
        sector.scanned = true;
        std::cout << "\nEscaneo completado. Resultado: " << sectorName(sector.type) << ".\n";
        switch (sector.type) {
            case SectorType::Asteroid:
                std::cout << "Se detectan depositos minerales. Usa la opcion 4 para extraer.\n";
                break;
            case SectorType::Planet:
                std::cout << "Atmosfera estable. Podria haber muestras cientificas.\n";
                break;
            case SectorType::Nebula:
                std::cout << "Interferencia electromagnetica elevada. Navega con cuidado.\n";
                break;
            case SectorType::Derelict:
                std::cout << "Se detecta una estructura artificial sin energia.\n";
                break;
            case SectorType::Empty:
                std::cout << "No se detectan objetos relevantes.\n";
                break;
            default: break;
        }
    }

    void travel() {
        if (state_.fuel < 5) {
            std::cout << "\nCombustible insuficiente. Necesitas al menos 5 unidades.\n";
            return;
        }
        std::cout << "\nDireccion de salto: 1=Norte  2=Este  3=Sur  4=Oeste\n";
        const int direction = readInt("Direccion: ", 1, 4);
        Position destination = state_.position;
        if (direction == 1) ++destination.y;
        else if (direction == 2) ++destination.x;
        else if (direction == 3) --destination.y;
        else --destination.x;

        if (std::abs(destination.x) > MAP_LIMIT || std::abs(destination.y) > MAP_LIMIT) {
            std::cout << "\nLimite cartografico alcanzado. Elige otra direccion.\n";
            return;
        }

        const int fuelCost = 5;
        state_.fuel -= fuelCost;
        state_.day++;
        state_.position = destination;
        Sector& sector = sectorAt(destination);
        const bool firstVisit = !sector.visited;
        sector.visited = true;

        std::cout << "\nSalto completado. Nueva posicion: [" << destination.x
                  << ", " << destination.y << "].\n"
                  << "Sector: " << sectorName(sector.type) << ".\n";
        if (firstVisit) triggerDiscovery(sector);
        else std::cout << "Estas regresando a un sector ya registrado.\n";
        travelHazard(sector.type);
        checkMission();
    }

    void triggerDiscovery(const Sector& sector) {
        switch (sector.type) {
            case SectorType::Asteroid:
                std::cout << "Descubrimiento: campo de asteroides con posibles minerales.\n";
                break;
            case SectorType::Planet:
                std::cout << "Descubrimiento: planeta candidato para investigacion.\n";
                break;
            case SectorType::Nebula:
                std::cout << "Descubrimiento: nebulosa densa. Los sensores pierden precision.\n";
                break;
            case SectorType::Derelict:
                std::cout << "Descubrimiento: nave abandonada a la deriva.\n";
                break;
            case SectorType::Empty:
                std::cout << "Descubrimiento: sector vacio. No hay senales detectables.\n";
                break;
            default: break;
        }
    }

    void travelHazard(SectorType type) {
        Random random(state_.worldSeed ^ static_cast<std::uint32_t>(state_.day * 7919));
        int hazardChance = (type == SectorType::Nebula) ? 38 : 14;
        if (random.chance(hazardChance)) {
            const int damage = random.between(5, 15);
            if (state_.shield >= damage) {
                state_.shield -= damage;
                std::cout << "\nALERTA: turbulencia espacial. Escudos -" << damage << ".\n";
            } else {
                const int remaining = damage - state_.shield;
                state_.shield = 0;
                state_.hull = std::max(0, state_.hull - remaining);
                std::cout << "\nALERTA: impacto. Escudos agotados; casco -" << remaining << ".\n";
            }
            if (state_.hull == 0) {
                std::cout << "La nave esta gravemente danada. Repara antes de continuar.\n";
            }
        }
    }

    void mineResources() {
        Sector& sector = currentSector();
        if (sector.type != SectorType::Asteroid) {
            std::cout << "\nNo hay un campo de asteroides en este sector.\n";
            return;
        }
        if (sector.depleted || sector.richness <= 0) {
            std::cout << "\nLos depositos de este sector estan agotados.\n";
            return;
        }
        const int amount = std::min(sector.richness, 2 + (state_.fuel > 30 ? 2 : 1));
        sector.richness -= amount;
        state_.minerals += amount;
        state_.fuel = std::max(0, state_.fuel - 2);
        if (sector.richness == 0) sector.depleted = true;
        std::cout << "\nExtraccion finalizada: +" << amount << " minerales.\n"
                  << "Deposito restante: " << sector.richness << ". Combustible -2.\n";
        checkMission();
    }

    void exploreSector() {
        Sector& sector = currentSector();
        if (!sector.scanned) {
            std::cout << "\nPrimero debes escanear el sector (opcion 2).\n";
            return;
        }
        if (sector.explored) {
            std::cout << "\nEste lugar ya fue investigado.\n";
            return;
        }
        if (sector.type != SectorType::Planet && sector.type != SectorType::Derelict) {
            std::cout << "\nNo hay un sitio adecuado para una exploracion detallada.\n";
            return;
        }
        if (state_.hull < 15 || state_.fuel < 3) {
            std::cout << "\nLa nave necesita al menos 15% de casco y 3 unidades de combustible.\n";
            return;
        }
        sector.explored = true;
        state_.fuel -= 3;
        Random random(state_.worldSeed ^ static_cast<std::uint32_t>(
            (state_.position.x + 50) * 131 + (state_.position.y + 50) * 977));
        if (sector.type == SectorType::Derelict) {
            const int data = random.between(1, 3);
            state_.researchData += data;
            const int creditsFound = random.between(10, 35);
            state_.credits += creditsFound;
            std::cout << "\nExploracion de la nave completada. Datos recuperados: +" << data
                      << ". Creditos recuperados: +" << creditsFound << ".\n";
        } else {
            const int data = random.between(1, 2);
            const int mineralsFound = random.between(1, 3);
            state_.researchData += data;
            state_.minerals += mineralsFound;
            std::cout << "\nMuestras planetarias obtenidas: +" << data
                      << " datos cientificos y +" << mineralsFound << " minerales.\n";
        }
        checkMission();
    }

    void refuel() {
        if (state_.fuel >= MAX_FUEL) {
            std::cout << "\nLos tanques ya estan llenos.\n";
            return;
        }
        const int missing = MAX_FUEL - state_.fuel;
        const int affordable = state_.credits / 2;
        const int amount = std::min(missing, affordable);
        if (amount <= 0) {
            std::cout << "\nNo tienes creditos suficientes. Cada unidad cuesta 2 cr.\n";
            return;
        }
        const int cost = amount * 2;
        state_.fuel += amount;
        state_.credits -= cost;
        std::cout << "\nReabastecimiento: +" << amount << " combustible. Costo: "
                  << cost << " cr.\n";
    }

    void repairShip() {
        if (state_.hull >= MAX_HULL && state_.shield >= MAX_SHIELD) {
            std::cout << "\nLa nave esta en condiciones optimas.\n";
            return;
        }
        const int hullMissing = MAX_HULL - state_.hull;
        const int shieldMissing = MAX_SHIELD - state_.shield;
        const int budgetUnits = state_.credits / 3;
        if (budgetUnits <= 0) {
            std::cout << "\nNo tienes creditos suficientes para reparar.\n";
            return;
        }
        int remaining = budgetUnits;
        const int hullRepair = std::min(hullMissing, remaining);
        state_.hull += hullRepair;
        remaining -= hullRepair;
        const int shieldRepair = std::min(shieldMissing, remaining);
        state_.shield += shieldRepair;
        const int usedUnits = hullRepair + shieldRepair;
        const int cost = usedUnits * 3;
        state_.credits -= cost;
        std::cout << "\nReparacion completada: casco +" << hullRepair
                  << ", escudos +" << shieldRepair << ". Costo: " << cost << " cr.\n";
    }

    void tradeAtBase() {
        if (!(state_.position == Position{0, 0})) {
            std::cout << "\nEl mercado orbital solo esta disponible en la base [0, 0].\n";
            return;
        }
        if (state_.minerals == 0 && state_.researchData == 0) {
            std::cout << "\nNo tienes recursos para vender.\n";
            return;
        }
        const int mineralRevenue = state_.minerals * 8;
        const int dataRevenue = state_.researchData * 20;
        state_.credits += mineralRevenue + dataRevenue;
        std::cout << "\nTransaccion completada:\n"
                  << "  Minerales: " << state_.minerals << " x 8 cr = " << mineralRevenue << " cr\n"
                  << "  Datos: " << state_.researchData << " x 20 cr = " << dataRevenue << " cr\n"
                  << "  Total recibido: " << mineralRevenue + dataRevenue << " cr\n";
        state_.minerals = 0;
        state_.researchData = 0;
    }

    void checkMission() {
        if (!state_.missionCompleted && state_.minerals >= 15 &&
            state_.researchData >= 3 && state_.position == Position{0, 0}) {
            state_.missionCompleted = true;
            state_.credits += 250;
            std::cout << "\n*** MISION COMPLETADA ***\n"
                      << "Has regresado con los recursos solicitados.\n"
                      << "Recompensa de la Federacion: +250 creditos.\n";
        }
    }

    void loadGame() {
        std::ifstream input(SAVE_FILE);
        if (!input) {
            std::cout << "\nNo existe una partida guardada en '" << SAVE_FILE << "'.\n";
            return;
        }

        GameState candidate;
        std::string header;
        if (!std::getline(input, header) || header != "STARFALL_SAVE_V1" ||
            !(input >> std::quoted(candidate.captain)) ||
            !(input >> candidate.worldSeed >> candidate.day >> candidate.credits
                   >> candidate.fuel >> candidate.hull >> candidate.shield
                   >> candidate.minerals >> candidate.researchData
                   >> candidate.position.x >> candidate.position.y
                   >> candidate.missionCompleted)) {
            std::cout << "\nEl archivo de guardado esta corrupto o no es compatible.\n";
            return;
        }

        std::size_t sectorCount = 0;
        if (!(input >> sectorCount) || sectorCount == 0 || sectorCount > 1681) {
            std::cout << "\nEl archivo contiene un numero de sectores no valido.\n";
            return;
        }

        if (candidate.captain.empty() || candidate.captain.size() > 40 ||
            candidate.day < 1 || candidate.credits < 0 ||
            candidate.fuel < 0 || candidate.fuel > MAX_FUEL ||
            candidate.hull < 0 || candidate.hull > MAX_HULL ||
            candidate.shield < 0 || candidate.shield > MAX_SHIELD ||
            candidate.minerals < 0 || candidate.researchData < 0 ||
            std::abs(candidate.position.x) > MAP_LIMIT ||
            std::abs(candidate.position.y) > MAP_LIMIT) {
            std::cout << "\nEl archivo contiene valores fuera de rango.\n";
            return;
        }

        for (std::size_t i = 0; i < sectorCount; ++i) {
            Position position;
            std::string typeCode;
            Sector sector;
            if (!(input >> position.x >> position.y >> typeCode >> sector.richness
                        >> sector.visited >> sector.scanned >> sector.depleted
                        >> sector.explored) ||
                std::abs(position.x) > MAP_LIMIT ||
                std::abs(position.y) > MAP_LIMIT ||
                sector.richness < 0 || sector.richness > 9 ||
                !parseSectorCode(typeCode, sector.type) ||
                !candidate.sectors.emplace(position, sector).second) {
                std::cout << "\nSe encontro un registro de sector invalido.\n";
                return;
            }
        }

        if (candidate.sectors.find(candidate.position) == candidate.sectors.end() ||
            candidate.sectors.find(Position{0, 0}) == candidate.sectors.end()) {
            std::cout << "\nLa partida no contiene la posicion actual o la base.\n";
            return;
        }

        state_ = std::move(candidate);
        std::cout << "\nPartida cargada correctamente. Bienvenido de nuevo, "
                  << state_.captain << ".\n";
    }

    void saveGame() const {
        const std::string temporaryFile = std::string(SAVE_FILE) + ".tmp";
        std::ofstream output(temporaryFile, std::ios::trunc);
        if (!output) {
            std::cout << "\nNo se pudo crear el archivo de guardado.\n";
            return;
        }
        output << "STARFALL_SAVE_V1\n";
        output << std::quoted(state_.captain) << '\n';
        output << state_.worldSeed << ' ' << state_.day << ' ' << state_.credits << ' '
               << state_.fuel << ' ' << state_.hull << ' ' << state_.shield << ' '
               << state_.minerals << ' ' << state_.researchData << ' '
               << state_.position.x << ' ' << state_.position.y << ' '
               << state_.missionCompleted << '\n';
        output << state_.sectors.size() << '\n';
        for (const auto& entry : state_.sectors) {
            const Position& p = entry.first;
            const Sector& s = entry.second;
            output << p.x << ' ' << p.y << ' ' << sectorCode(s.type) << ' '
                   << s.richness << ' ' << s.visited << ' ' << s.scanned << ' '
                   << s.depleted << ' ' << s.explored << '\n';
        }
        output.close();
        if (!output) {
            std::filesystem::remove(temporaryFile);
            std::cout << "\nError al escribir la partida.\n";
            return;
        }
        std::error_code error;
        std::filesystem::rename(temporaryFile, SAVE_FILE, error);
        if (error) {
            std::filesystem::remove(SAVE_FILE, error);
            error.clear();
            std::filesystem::rename(temporaryFile, SAVE_FILE, error);
        }
        if (error) {
            std::cout << "\nNo se pudo finalizar el guardado: " << error.message() << "\n";
        } else {
            std::cout << "\nPartida guardada en '" << SAVE_FILE << "'.\n";
        }
    }
};

} // namespace starfall

int main() {
    try {
        starfall::StarfallGame game;
        game.run();
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "Error fatal: " << exception.what() << '\n';
        return 1;
    }
}
