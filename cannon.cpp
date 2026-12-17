#include <mpi.h>
#include <cmath>
#include <fstream>
#include <iostream>
#include <vector>
#include <string>
#include <algorithm>

using namespace std;

// Cannon's algorithm for an n x n matrix using p = q*q MPI processes.
// The matrices are zero-padded to a multiple of q so every process gets
// an equally sized (N/q) x (N/q) block.

static void shiftBlock(vector<long long>& block, int count, int dest, int source,
                       MPI_Comm comm) {
    MPI_Sendrecv_replace(block.data(), count, MPI_LONG_LONG_INT, dest, 0,
                         source, 0, comm, MPI_STATUS_IGNORE);
}

int main(int argc, char** argv) {
    MPI_Init(&argc, &argv);

    int rank, p;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &p);

    int q = static_cast<int>(sqrt(static_cast<double>(p)) + 0.5);
    int valid = (q * q == p);
    if (!valid) {
        if (rank == 0)
            cerr << "Error: Cannon's method requires a square number of processes (p = q*q).\n";
        MPI_Finalize();
        return 1;
    }

    string inputFile = (argc > 1) ? argv[1] : "input.txt";
    string outputFile = (argc > 2) ? argv[2] : "output.txt";

    int n = 0, inputOK = 1;
    vector<long long> A, B;
    if (rank == 0) {
        ifstream in(inputFile);
        if (!in) {
            cerr << "Error: cannot open input file: " << inputFile << '\n';
            inputOK = 0;
        } else {
            in >> n;
            if (!in || n <= 0 || p >= n) {
                cerr << "Error: input must contain n > p, followed by two n x n matrices.\n";
                inputOK = 0;
            } else {
                A.resize(static_cast<size_t>(n) * n);
                B.resize(static_cast<size_t>(n) * n);
                for (auto& x : A) if (!(in >> x)) inputOK = 0;
                for (auto& x : B) if (!(in >> x)) inputOK = 0;
                if (!inputOK) cerr << "Error: input file does not contain all matrix elements.\n";
            }
        }
    }

    MPI_Bcast(&inputOK, 1, MPI_INT, 0, MPI_COMM_WORLD);
    if (!inputOK) {
        MPI_Finalize();
        return 1;
    }
    MPI_Bcast(&n, 1, MPI_INT, 0, MPI_COMM_WORLD);

    const int N = ((n + q - 1) / q) * q; // padded matrix dimension
    const int blockSize = N / q;
    const int elementsPerBlock = blockSize * blockSize;

    // Create a periodic q x q Cartesian process grid.
    int dims[2] = {q, q};
    int periods[2] = {1, 1};
    MPI_Comm cart;
    MPI_Cart_create(MPI_COMM_WORLD, 2, dims, periods, 0, &cart);

    int coords[2];
    MPI_Cart_coords(cart, rank, 2, coords);
    const int row = coords[0];
    const int col = coords[1];

    // Root packs each process's block in Cartesian-rank order.
    vector<long long> sendA, sendB;
    if (rank == 0) {
        vector<long long> paddedA(static_cast<size_t>(N) * N, 0);
        vector<long long> paddedB(static_cast<size_t>(N) * N, 0);
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) {
                paddedA[static_cast<size_t>(i) * N + j] = A[static_cast<size_t>(i) * n + j];
                paddedB[static_cast<size_t>(i) * N + j] = B[static_cast<size_t>(i) * n + j];
            }

        sendA.resize(static_cast<size_t>(p) * elementsPerBlock);
        sendB.resize(static_cast<size_t>(p) * elementsPerBlock);
        for (int r = 0; r < q; ++r) {
            for (int c = 0; c < q; ++c) {
                int destination = r * q + c; // reorder=0, so cart rank == world rank
                size_t offset = static_cast<size_t>(destination) * elementsPerBlock;
                for (int i = 0; i < blockSize; ++i)
                    for (int j = 0; j < blockSize; ++j) {
                        size_t localIndex = offset + static_cast<size_t>(i) * blockSize + j;
                        size_t globalIndex = static_cast<size_t>(r * blockSize + i) * N + c * blockSize + j;
                        sendA[localIndex] = paddedA[globalIndex];
                        sendB[localIndex] = paddedB[globalIndex];
                    }
            }
        }
    }

    vector<long long> localA(elementsPerBlock), localB(elementsPerBlock);
    vector<long long> localC(elementsPerBlock, 0);
    MPI_Scatter(rank == 0 ? sendA.data() : nullptr, elementsPerBlock, MPI_LONG_LONG_INT,
                localA.data(), elementsPerBlock, MPI_LONG_LONG_INT, 0, cart);
    MPI_Scatter(rank == 0 ? sendB.data() : nullptr, elementsPerBlock, MPI_LONG_LONG_INT,
                localB.data(), elementsPerBlock, MPI_LONG_LONG_INT, 0, cart);

    // Initial alignment: shift A left by process-row steps and B up by
    // process-column steps (the initial skew in Cannon's algorithm).
    int aSource, aDest, bSource, bDest;
    MPI_Cart_shift(cart, 1, -1, &aSource, &aDest); // source=right, dest=left
    for (int step = 0; step < row; ++step)
        shiftBlock(localA, elementsPerBlock, aDest, aSource, cart);

    MPI_Cart_shift(cart, 0, -1, &bSource, &bDest); // source=below, dest=above
    for (int step = 0; step < col; ++step)
        shiftBlock(localB, elementsPerBlock, bDest, bSource, cart);

    // q multiply-and-shift phases.
    for (int phase = 0; phase < q; ++phase) {
        for (int i = 0; i < blockSize; ++i)
            for (int k = 0; k < blockSize; ++k) {
                long long aik = localA[static_cast<size_t>(i) * blockSize + k];
                for (int j = 0; j < blockSize; ++j)
                    localC[static_cast<size_t>(i) * blockSize + j] +=
                        aik * localB[static_cast<size_t>(k) * blockSize + j];
            }

        if (phase != q - 1) {
            shiftBlock(localA, elementsPerBlock, aDest, aSource, cart); // A left
            shiftBlock(localB, elementsPerBlock, bDest, bSource, cart); // B up
        }
    }

    vector<long long> gathered;
    if (rank == 0) gathered.resize(static_cast<size_t>(p) * elementsPerBlock);
    MPI_Gather(localC.data(), elementsPerBlock, MPI_LONG_LONG_INT,
               rank == 0 ? gathered.data() : nullptr, elementsPerBlock,
               MPI_LONG_LONG_INT, 0, cart);

    if (rank == 0) {
        vector<long long> C(static_cast<size_t>(n) * n, 0);
        for (int r = 0; r < q; ++r)
            for (int c = 0; c < q; ++c) {
                int sourceRank = r * q + c;
                size_t offset = static_cast<size_t>(sourceRank) * elementsPerBlock;
                for (int i = 0; i < blockSize; ++i)
                    for (int j = 0; j < blockSize; ++j) {
                        int globalRow = r * blockSize + i;
                        int globalCol = c * blockSize + j;
                        if (globalRow < n && globalCol < n)
                            C[static_cast<size_t>(globalRow) * n + globalCol] =
                                gathered[offset + static_cast<size_t>(i) * blockSize + j];
                    }
            }

        ofstream out(outputFile);
        if (!out) {
            cerr << "Error: cannot write output file: " << outputFile << '\n';
            MPI_Comm_free(&cart);
            MPI_Finalize();
            return 1;
        }
        out << "Product matrix (A x B), n = " << n << "\n";
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < n; ++j) {
                if (j) out << ' ';
                out << C[static_cast<size_t>(i) * n + j];
            }
            out << '\n';
        }
        cout << "Matrix product written to " << outputFile << " using " << p
             << " processes (" << q << " x " << q << " grid).\n";
    }

    MPI_Comm_free(&cart);
    MPI_Finalize();
    return 0;
}
