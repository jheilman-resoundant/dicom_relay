#include "dcmtk/config/osconfig.h"
#include "dcmtk/dcmnet/assoc.h"
#include "dcmtk/dcmnet/dimse.h"
#include "dcmtk/dcmdata/dctk.h"
#include "dcmtk/ofstd/ofstd.h"
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include "process_server.h"

constexpr int timeout = 60;

static void check(OFCondition c)
{
    if (c.bad()) throw std::runtime_error(c.text());
}

// Parameters belong to the association once ASC_requestAssociation creates it.
struct Connection {
    T_ASC_Association* assoc = nullptr;
    T_ASC_Parameters* params = nullptr;
    ~Connection() {
        if (assoc) { ASC_dropAssociation(assoc); ASC_destroyAssociation(&assoc); }
        else if (params) ASC_destroyAssociationParameters(&params);
    }
};

static void relay(T_ASC_Network* network, T_ASC_Association* incoming,
                  const std::string& peer, const char* called, const char* calling)
{
    Connection outgoing;
    try {
#if PACKAGE_VERSION_NUMBER >= 368
        check(ASC_createAssociationParameters(&outgoing.params, ASC_DEFAULTMAXPDU, timeout));
#else
        // Older distro packages expose the connection timeout as a global.
        dcmConnectionTimeout.set(timeout);
        check(ASC_createAssociationParameters(&outgoing.params, ASC_DEFAULTMAXPDU));
#endif
        check(ASC_setAPTitles(outgoing.params, calling, called, nullptr));
        check(ASC_setPresentationAddresses(outgoing.params, "localhost", peer.c_str()));
        const int count = ASC_countPresentationContexts(incoming->params);
        for (int i = 0; i < count; ++i) {
            T_ASC_PresentationContext pc{};
            check(ASC_getPresentationContext(incoming->params, i, &pc));
            const char* syntaxes[DICOM_MAXTRANSFERSYNTAXES];
            for (int j = 0; j < pc.transferSyntaxCount; ++j)
                syntaxes[j] = pc.proposedTransferSyntaxes[j];
            check(ASC_addPresentationContext(outgoing.params, pc.presentationContextID,
                  pc.abstractSyntax, syntaxes, pc.transferSyntaxCount));
        }
        check(ASC_requestAssociation(network, outgoing.params, &outgoing.assoc,
                                    nullptr, nullptr, DUL_BLOCK, timeout));
        // Use exactly the destination's chosen syntax: no pixel transcoding needed.
        for (int i = 0; i < count; ++i) {
            T_ASC_PresentationContext pc{};
            check(ASC_getPresentationContext(outgoing.assoc->params, i, &pc));
            if (pc.resultReason == ASC_P_ACCEPTANCE)
                check(ASC_acceptPresentationContext(incoming->params,
                      pc.presentationContextID, pc.acceptedTransferSyntax));
            else
                check(ASC_refusePresentationContext(incoming->params,
                      pc.presentationContextID, pc.resultReason));
        }
        check(ASC_acknowledgeAssociation(incoming));
        std::cout << "Association connected to " << peer << std::endl;
        for (;;) {
            T_DIMSE_Message message{};
            T_ASC_PresentationContextID context = 0;
            OFCondition c = DIMSE_receiveCommand(incoming, DIMSE_NONBLOCKING, timeout,
                                                 &context, &message, nullptr);
            if (c == DUL_PEERREQUESTEDRELEASE) {
                check(ASC_releaseAssociation(outgoing.assoc));
                check(ASC_acknowledgeRelease(incoming));
                return;
            }
            check(c);
            if (message.CommandField == DIMSE_C_ECHO_RQ) {
                check(DIMSE_sendEchoResponse(incoming, context, &message.msg.CEchoRQ,
                                            STATUS_Success, nullptr));
                continue;
            }
            if (message.CommandField != DIMSE_C_STORE_RQ)
                throw std::runtime_error("Only C-STORE and C-ECHO are supported");
            auto& request = message.msg.CStoreRQ;
            T_ASC_PresentationContext pc{};
            check(ASC_findAcceptedPresentationContext(incoming->params, context, &pc));
            if (std::string(pc.abstractSyntax) != request.AffectedSOPClassUID ||
                request.DataSetType == DIMSE_DATASET_NULL)
                throw std::runtime_error("Invalid C-STORE command");
            DcmDataset* raw = nullptr;
            T_ASC_PresentationContextID dataContext = 0;
            c = DIMSE_receiveDataSetInMemory(incoming, DIMSE_NONBLOCKING, timeout,
                                            &dataContext, &raw, nullptr, nullptr);
            std::unique_ptr<DcmDataset> dataset(raw);
            check(c);
            if (dataContext != context)
                throw std::runtime_error("Command/dataset presentation context mismatch");
            T_DIMSE_C_StoreRQ forwarded = request;
            forwarded.MessageID = outgoing.assoc->nextMsgID++;
            T_DIMSE_C_StoreRSP response{};
            DcmDataset* detail = nullptr;
            c = DIMSE_storeUser(outgoing.assoc, context, &forwarded, nullptr,
                                dataset.get(), nullptr, nullptr, DIMSE_NONBLOCKING,
                                timeout, &response, &detail);
            std::unique_ptr<DcmDataset> statusDetail(detail);
            if (c.bad()) response.DimseStatus = STATUS_STORE_Refused_OutOfResources;
            check(DIMSE_sendStoreResponse(incoming, context, &request, &response, detail));
            std::cout << "C-STORE status 0x" << std::hex << response.DimseStatus
                      << std::dec << std::endl;
            check(c);
        }
    } catch (...) {
        if (outgoing.assoc) ASC_abortAssociation(outgoing.assoc);
        ASC_abortAssociation(incoming);
        throw;
    }
}

static int port(const char* value)
{
    std::string s(value);
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("Ports must be integers from 1 to 65535");
    int n = std::stoi(s);
    if (n < 1 || n > 65535) throw std::runtime_error("Port out of range");
    return n;
}

int main(int argc, char** argv)
{
    process_server::Socket childSocket = process_server::invalidSocket;
#ifdef _WIN32
    // Internal arguments appended by the parent, after all user arguments.
    if (argc >= 3 && std::string(argv[argc - 2]) == "--child-socket") {
        try {
            std::string value(argv[argc - 1]);
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                throw std::runtime_error("Invalid child socket");
            childSocket = static_cast<process_server::Socket>(std::stoull(value));
            if (childSocket == process_server::invalidSocket)
                throw std::runtime_error("Invalid child socket");
        } catch (const std::exception&) { return 1; }
        argc -= 2;
    }
#endif
    if (argc > 7 || (argc > 1 && std::string(argv[1]) == "--help")) {
        std::cout << "Usage: dicom_relay [listen-port=15002] [host=localhost] "
                     "[port=15003] [called-AET=HEPPLUS] [calling-AET=RELAY] "
                     "[max-associations=8]\n";
        return argc > 7 ? 1 : 0;
    }
    T_ASC_Network* network = nullptr;
    OFStandard::initializeNetwork();
    int result = 0;
    try {
        int listen = argc > 1 ? port(argv[1]) : 15002;
        std::string host = argc > 2 ? argv[2] : "localhost";
        int destination = argc > 3 ? port(argv[3]) : 15003;
        const char* called = argc > 4 ? argv[4] : "HEPPLUS";
        const char* calling = argc > 5 ? argv[5] : "RELAY";
        int maximum = 8;
        if (argc > 6) {
            std::string value(argv[6]);
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                throw std::runtime_error("Maximum associations must be a positive integer");
            maximum = std::stoi(value);
            if (maximum < 1) throw std::runtime_error("Maximum associations must be a positive integer");
        }
        for (const char* ae : {called, calling}) {
            std::string s(ae);
            if (s.empty() || s.size() > 16 || s.find_first_not_of(' ') == std::string::npos ||
                s.find('\\') != std::string::npos || s.find_first_of("\r\n\t") != std::string::npos)
                throw std::runtime_error("AE titles must contain 1-16 valid characters");
        }
        std::string peer = host + ":" + std::to_string(destination);
        if (childSocket == process_server::invalidSocket) {
            std::cout << "Listening on " << listen << "; forwarding to " << peer
                      << " (" << called << "); max associations " << maximum << std::endl;
            childSocket = process_server::serve(listen, maximum, argc, argv);
        }
        DUL_markProcessAsForkedChild();
        dcmExternalSocketHandle.set(childSocket);
        check(ASC_initializeNetwork(NET_ACCEPTORREQUESTOR, listen, timeout, &network));
        {
            Connection incoming;
            check(ASC_receiveAssociation(network, &incoming.assoc, ASC_DEFAULTMAXPDU,
                                         nullptr, nullptr, OFFalse, DUL_BLOCK, timeout));
            dcmExternalSocketHandle.set(process_server::invalidSocket);
            relay(network, incoming.assoc, peer, called, calling);
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        result = 1;
    }
    if (network) ASC_dropNetwork(&network);
    OFStandard::shutdownNetwork();
    return result;
}
