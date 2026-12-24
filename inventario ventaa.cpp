#include <algorithm>
#include <cmath>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>

namespace fs = std::filesystem;

struct Product {
    int id{};
    std::string name;
    std::string category;
    double price{};
    int stock{};
    int minimumStock{};
};

struct SaleLine {
    int productId{};
    std::string productName;
    int quantity{};
    double unitPrice{};
};

struct Sale {
    int id{};
    std::string date;
    std::vector<SaleLine> items;
    double total{};
};

// Entrada segura: lee una linea completa y valida el contenido.
int readInt(const std::string& prompt, int minimum, int maximum) {
    while (true) {
        std::cout << prompt;
        std::string line;
        if (!std::getline(std::cin, line)) {
            throw std::runtime_error("Entrada cerrada.");
        }

        std::istringstream input(line);
        long long value{};
        char extra{};
        if ((input >> value) && !(input >> extra) &&
            value >= minimum && value <= maximum) {
            return static_cast<int>(value);
        }
        std::cout << "Valor no valido. Introduce un entero entre "
                  << minimum << " y " << maximum << ".\n";
    }
}

double readDouble(const std::string& prompt, double minimum, double maximum) {
    while (true) {
        std::cout << prompt;
        std::string line;
        if (!std::getline(std::cin, line)) {
            throw std::runtime_error("Entrada cerrada.");
        }

        std::istringstream input(line);
        double value{};
        char extra{};
        if ((input >> value) && !(input >> extra) && std::isfinite(value) &&
            value >= minimum && value <= maximum) {
            return value;
        }
        std::cout << "Valor no valido. Introduce un numero entre "
                  << minimum << " y " << maximum << ".\n";
    }
}

std::string readText(const std::string& prompt) {
    while (true) {
        std::cout << prompt;
        std::string value;
        if (!std::getline(std::cin, value)) {
            throw std::runtime_error("Entrada cerrada.");
        }
        if (value.find_first_not_of(" \t\r\n") != std::string::npos) {
            return value;
        }
        std::cout << "El campo no puede quedar vacio.\n";
    }
}

bool askYesNo(const std::string& prompt) {
    while (true) {
        std::cout << prompt << " (s/n): ";
        std::string answer;
        if (!std::getline(std::cin, answer)) {
            throw std::runtime_error("Entrada cerrada.");
        }
        std::transform(answer.begin(), answer.end(), answer.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (answer == "s" || answer == "si" || answer == "sí") return true;
        if (answer == "n" || answer == "no") return false;
        std::cout << "Responde s o n.\n";
    }
}

std::string currentDateTime() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    std::ostringstream output;
    output << std::put_time(&local, "%Y-%m-%d %H:%M:%S");
    return output.str();
}

std::string lowerCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string money(double amount) {
    std::ostringstream output;
    output << "$" << std::fixed << std::setprecision(2) << amount;
    return output.str();
}

class StoreManager {
public:
    explicit StoreManager(std::string databasePath)
        : databasePath_(std::move(databasePath)) {}

    void load() {
        if (!fs::exists(databasePath_)) {
            std::cout << "No existe una base de datos previa. Se creara una nueva.\n";
            return;
        }

        std::ifstream input(databasePath_);
        if (!input) throw std::runtime_error("No se pudo abrir la base de datos.");

        std::string signature;
        int version{};
        if (!(input >> signature >> version) || signature != "STORE_DB" || version != 1) {
            throw std::runtime_error("Formato de base de datos desconocido o corrupto.");
        }

        std::size_t productCount{};
        if (!(input >> productCount) || productCount > 1000000) {
            throw std::runtime_error("Cantidad de productos invalida en la base de datos.");
        }

        std::vector<Product> loadedProducts;
        loadedProducts.reserve(productCount);
        int maximumProductId = 0;
        for (std::size_t i = 0; i < productCount; ++i) {
            Product p;
            if (!(input >> p.id >> std::quoted(p.name) >> std::quoted(p.category)
                         >> p.price >> p.stock >> p.minimumStock) ||
                p.id <= 0 || p.name.empty() || p.price < 0 ||
                !std::isfinite(p.price) || p.stock < 0 || p.minimumStock < 0) {
                throw std::runtime_error("Registro de producto invalido en la base de datos.");
            }
            maximumProductId = std::max(maximumProductId, p.id);
            loadedProducts.push_back(std::move(p));
        }

        std::size_t saleCount{};
        if (!(input >> saleCount) || saleCount > 1000000) {
            throw std::runtime_error("Cantidad de ventas invalida en la base de datos.");
        }

        std::vector<Sale> loadedSales;
        loadedSales.reserve(saleCount);
        int maximumSaleId = 0;
        for (std::size_t i = 0; i < saleCount; ++i) {
            Sale sale;
            std::size_t lineCount{};
            if (!(input >> sale.id >> std::quoted(sale.date) >> sale.total >> lineCount) ||
                sale.id <= 0 || !std::isfinite(sale.total) || sale.total < 0 ||
                lineCount > 100000) {
                throw std::runtime_error("Registro de venta invalido en la base de datos.");
            }
            sale.items.reserve(lineCount);
            for (std::size_t j = 0; j < lineCount; ++j) {
                SaleLine line;
                if (!(input >> line.productId >> std::quoted(line.productName)
                             >> line.quantity >> line.unitPrice) ||
                    line.productId <= 0 || line.productName.empty() ||
                    line.quantity <= 0 || !std::isfinite(line.unitPrice) ||
                    line.unitPrice < 0) {
                    throw std::runtime_error("Detalle de venta invalido en la base de datos.");
                }
                sale.items.push_back(std::move(line));
            }
            maximumSaleId = std::max(maximumSaleId, sale.id);
            loadedSales.push_back(std::move(sale));
        }

        products_ = std::move(loadedProducts);
        sales_ = std::move(loadedSales);
        nextProductId_ = maximumProductId + 1;
        nextSaleId_ = maximumSaleId + 1;
        std::cout << "Base de datos cargada: " << products_.size()
                  << " productos y " << sales_.size() << " ventas.\n";
    }

    bool save() const {
        const std::string temporaryPath = databasePath_ + ".tmp";
        {
            std::ofstream output(temporaryPath, std::ios::trunc);
            if (!output) return false;

            output << "STORE_DB 1\n";
            output << products_.size() << '\n';
            output << std::setprecision(17);
            for (const Product& p : products_) {
                output << p.id << ' ' << std::quoted(p.name) << ' '
                       << std::quoted(p.category) << ' ' << p.price << ' '
                       << p.stock << ' ' << p.minimumStock << '\n';
            }

            output << sales_.size() << '\n';
            for (const Sale& sale : sales_) {
                output << sale.id << ' ' << std::quoted(sale.date) << ' '
                       << sale.total << ' ' << sale.items.size() << '\n';
                for (const SaleLine& line : sale.items) {
                    output << line.productId << ' '
                           << std::quoted(line.productName) << ' '
                           << line.quantity << ' ' << line.unitPrice << '\n';
                }
            }
            output.flush();
            if (!output) {
                output.close();
                std::error_code ignored;
                fs::remove(temporaryPath, ignored);
                return false;
            }
        }

        std::error_code error;
        fs::rename(temporaryPath, databasePath_, error);
        if (error) {
            // En algunos sistemas rename no reemplaza un archivo existente.
            std::error_code removeError;
            fs::remove(databasePath_, removeError);
            error.clear();
            fs::rename(temporaryPath, databasePath_, error);
        }
        if (error) {
            std::error_code ignored;
            fs::remove(temporaryPath, ignored);
            return false;
        }
        return true;
    }

    void addProduct() {
        Product p;
        p.id = nextProductId_;
        p.name = readText("Nombre del producto: ");
        p.category = readText("Categoria: ");
        p.price = readDouble("Precio: $", 0.0, 1000000000.0);
        p.stock = readInt("Existencias iniciales: ", 0, 1000000000);
        p.minimumStock = readInt("Alerta de stock minimo: ", 0, 1000000000);

        products_.push_back(p);
        if (!save()) {
            products_.pop_back();
            std::cout << "Error al guardar. El producto no fue agregado.\n";
            return;
        }
        ++nextProductId_;
        std::cout << "Producto agregado. ID asignado: " << p.id << "\n";
    }

    void listProducts() const {
        if (products_.empty()) {
            std::cout << "No hay productos registrados.\n";
            return;
        }
        std::cout << "\n" << std::left << std::setw(6) << "ID"
                  << std::setw(26) << "PRODUCTO" << std::setw(18) << "CATEGORIA"
                  << std::right << std::setw(13) << "PRECIO"
                  << std::setw(10) << "STOCK" << std::setw(10) << "MINIMO" << "\n";
        std::cout << std::string(83, '-') << "\n";
        for (const Product& p : products_) {
            std::cout << std::left << std::setw(6) << p.id
                      << std::setw(26) << p.name.substr(0, 25)
                      << std::setw(18) << p.category.substr(0, 17)
                      << std::right << std::setw(13) << money(p.price)
                      << std::setw(10) << p.stock
                      << std::setw(10) << p.minimumStock << "\n";
        }
    }

    void searchProduct() const {
        const std::string query = lowerCopy(readText("Buscar por nombre o categoria: "));
        bool found = false;
        for (const Product& p : products_) {
            if (lowerCopy(p.name).find(query) != std::string::npos ||
                lowerCopy(p.category).find(query) != std::string::npos) {
                printProductDetails(p);
                found = true;
            }
        }
        if (!found) std::cout << "No se encontraron coincidencias.\n";
    }

    void editProduct() {
        Product* p = findProduct(readInt("ID del producto a editar: ", 1,
                                          std::numeric_limits<int>::max()));
        if (!p) {
            std::cout << "No existe un producto con ese ID.\n";
            return;
        }
        const Product old = *p;
        std::cout << "Editando: " << p->name << "\n";
        p->name = readText("Nuevo nombre: ");
        p->category = readText("Nueva categoria: ");
        p->price = readDouble("Nuevo precio: $", 0.0, 1000000000.0);
        p->minimumStock = readInt("Nuevo stock minimo: ", 0, 1000000000);
        if (!save()) {
            *p = old;
            std::cout << "Error al guardar. Se revirtieron los cambios.\n";
            return;
        }
        std::cout << "Producto actualizado.\n";
    }

    void restockProduct() {
        Product* p = findProduct(readInt("ID del producto: ", 1,
                                          std::numeric_limits<int>::max()));
        if (!p) {
            std::cout << "Producto no encontrado.\n";
            return;
        }
        const int oldStock = p->stock;
        const int amount = readInt("Unidades que ingresan: ", 1,
                                   std::numeric_limits<int>::max() - oldStock);
        p->stock += amount;
        if (!save()) {
            p->stock = oldStock;
            std::cout << "Error al guardar. Se revirtio el movimiento.\n";
            return;
        }
        std::cout << "Stock actualizado. Existencias actuales: " << p->stock << "\n";
    }

    void deleteProduct() {
        const int id = readInt("ID del producto a eliminar: ", 1,
                               std::numeric_limits<int>::max());
        auto it = std::find_if(products_.begin(), products_.end(),
            [id](const Product& p) { return p.id == id; });
        if (it == products_.end()) {
            std::cout << "Producto no encontrado.\n";
            return;
        }
        std::cout << "Se eliminara: " << it->name << "\n";
        if (!askYesNo("Confirmar eliminacion")) return;

        const auto position = static_cast<std::size_t>(std::distance(products_.begin(), it));
        Product removed = *it;
        products_.erase(it);
        if (!save()) {
            products_.insert(products_.begin() + static_cast<std::ptrdiff_t>(position), removed);
            std::cout << "Error al guardar. Se cancelo la eliminacion.\n";
            return;
        }
        std::cout << "Producto eliminado. El historial de ventas se conserva.\n";
    }

    void registerSale() {
        struct CartItem { int productId; int quantity; };
        std::vector<CartItem> cart;

        std::cout << "\n--- NUEVA VENTA ---\n";
        listProducts();
        std::cout << "Agrega productos por ID. Escribe 0 para terminar.\n";

        while (true) {
            const int id = readInt("ID del producto (0 para finalizar): ", 0,
                                   std::numeric_limits<int>::max());
            if (id == 0) break;

            Product* p = findProduct(id);
            if (!p) {
                std::cout << "Producto no encontrado.\n";
                continue;
            }
            int alreadyInCart = 0;
            for (const CartItem& item : cart) {
                if (item.productId == id) alreadyInCart += item.quantity;
            }
            const int available = p->stock - alreadyInCart;
            if (available <= 0) {
                std::cout << "No hay existencias disponibles para agregar.\n";
                continue;
            }
            const int quantity = readInt("Cantidad (disponible " +
                std::to_string(available) + "): ", 1, available);
            cart.push_back({id, quantity});
        }

        if (cart.empty()) {
            std::cout << "Venta cancelada: no se agregaron productos.\n";
            return;
        }

        Sale sale;
        sale.id = nextSaleId_;
        sale.date = currentDateTime();
        for (const CartItem& item : cart) {
            const Product* p = findProduct(item.productId);
            if (!p) throw std::runtime_error("Un producto del carrito ya no existe.");
            sale.items.push_back({p->id, p->name, item.quantity, p->price});
            sale.total += p->price * item.quantity;
        }

        std::cout << "\nRESUMEN DE VENTA\n";
        for (const SaleLine& line : sale.items) {
            std::cout << "  " << line.quantity << " x " << line.productName
                      << " @ " << money(line.unitPrice) << " = "
                      << money(line.quantity * line.unitPrice) << "\n";
        }
        std::cout << "TOTAL: " << money(sale.total) << "\n";
        if (!askYesNo("Confirmar venta")) {
            std::cout << "Venta cancelada.\n";
            return;
        }

        for (const CartItem& item : cart) {
            Product* p = findProduct(item.productId);
            p->stock -= item.quantity;
        }
        sales_.push_back(sale);
        if (!save()) {
            sales_.pop_back();
            for (const CartItem& item : cart) {
                Product* p = findProduct(item.productId);
                p->stock += item.quantity;
            }
            std::cout << "Error al guardar. La venta fue revertida y no se registro.\n";
            return;
        }
        ++nextSaleId_;
        std::cout << "Venta registrada correctamente. Folio: " << sale.id << "\n";
    }

    void showSalesHistory() const {
        if (sales_.empty()) {
            std::cout << "Todavia no hay ventas registradas.\n";
            return;
        }
        for (const Sale& sale : sales_) {
            std::cout << "\nVenta #" << sale.id << " | " << sale.date
                      << " | Total: " << money(sale.total) << "\n";
            for (const SaleLine& line : sale.items) {
                std::cout << "  - " << line.productName << " | Cantidad: "
                          << line.quantity << " | Precio: " << money(line.unitPrice)
                          << "\n";
            }
        }
    }

    void showLowStock() const {
        bool found = false;
        std::cout << "\n--- PRODUCTOS CON STOCK BAJO ---\n";
        for (const Product& p : products_) {
            if (p.stock <= p.minimumStock) {
                std::cout << "ID " << p.id << " | " << p.name
                          << " | Stock: " << p.stock
                          << " | Minimo: " << p.minimumStock << "\n";
                found = true;
            }
        }
        if (!found) std::cout << "No hay productos por debajo del umbral de alerta.\n";
    }

    void showReport() const {
        double revenue = 0.0;
        long long unitsSold = 0;
        std::map<int, std::pair<std::string, long long>> bestSellers;
        for (const Sale& sale : sales_) {
            revenue += sale.total;
            for (const SaleLine& line : sale.items) {
                unitsSold += line.quantity;
                auto& entry = bestSellers[line.productId];
                entry.first = line.productName;
                entry.second += line.quantity;
            }
        }

        std::cout << "\n========== REPORTE GENERAL ==========\n";
        std::cout << "Productos en catalogo: " << products_.size() << "\n";
        std::cout << "Ventas registradas: " << sales_.size() << "\n";
        std::cout << "Unidades vendidas: " << unitsSold << "\n";
        std::cout << "Ingresos acumulados: " << money(revenue) << "\n";

        if (!bestSellers.empty()) {
            auto best = std::max_element(bestSellers.begin(), bestSellers.end(),
                [](const auto& a, const auto& b) {
                    return a.second.second < b.second.second;
                });
            std::cout << "Producto mas vendido: " << best->second.first
                      << " (" << best->second.second << " unidades)\n";
        }
        long long totalStock = 0;
        for (const Product& p : products_) totalStock += p.stock;
        std::cout << "Unidades actualmente en inventario: " << totalStock << "\n";
        std::cout << "=====================================\n";
    }

private:
    std::string databasePath_;
    std::vector<Product> products_;
    std::vector<Sale> sales_;
    int nextProductId_{1};
    int nextSaleId_{1};

    Product* findProduct(int id) {
        auto it = std::find_if(products_.begin(), products_.end(),
            [id](const Product& p) { return p.id == id; });
        return it == products_.end() ? nullptr : &(*it);
    }

    const Product* findProduct(int id) const {
        auto it = std::find_if(products_.begin(), products_.end(),
            [id](const Product& p) { return p.id == id; });
        return it == products_.end() ? nullptr : &(*it);
    }

    static void printProductDetails(const Product& p) {
        std::cout << "ID: " << p.id << " | " << p.name
                  << " | Categoria: " << p.category
                  << " | Precio: " << money(p.price)
                  << " | Stock: " << p.stock
                  << " | Minimo: " << p.minimumStock << "\n";
    }
};

void showMenu() {
    std::cout << "\n===========================================\n"
              << "       SISTEMA COMERCIAL - INVENTARIO\n"
              << "===========================================\n"
              << " 1. Registrar producto\n"
              << " 2. Mostrar inventario\n"
              << " 3. Buscar producto\n"
              << " 4. Editar producto\n"
              << " 5. Registrar entrada de stock\n"
              << " 6. Eliminar producto\n"
              << " 7. Registrar venta\n"
              << " 8. Historial de ventas\n"
              << " 9. Alertas de stock bajo\n"
              << "10. Reporte general\n"
              << " 0. Guardar y salir\n"
              << "-------------------------------------------\n";
}

int main() {
    try {
        StoreManager store("inventario.db");
        store.load();

        bool running = true;
        while (running) {
            showMenu();
            const int option = readInt("Selecciona una opcion: ", 0, 10);
            switch (option) {
                case 1: store.addProduct(); break;
                case 2: store.listProducts(); break;
                case 3: store.searchProduct(); break;
                case 4: store.editProduct(); break;
                case 5: store.restockProduct(); break;
                case 6: store.deleteProduct(); break;
                case 7: store.registerSale(); break;
                case 8: store.showSalesHistory(); break;
                case 9: store.showLowStock(); break;
                case 10: store.showReport(); break;
                case 0:
                    if (!store.save()) {
                        std::cout << "No se pudo guardar la base de datos.\n";
                        if (!askYesNo("Salir de todos modos")) break;
                    }
                    running = false;
                    std::cout << "Programa finalizado. Hasta pronto.\n";
                    break;
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "ERROR: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
