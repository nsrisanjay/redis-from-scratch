#include <iostream>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <vector>
#include <memory> // Keep each parser alive when the client vector moves.
#include <utility> // Move the client's parser into the vector.
#include <csignal>
#include<sys/epoll.h>

#include "protocol/resp_protocol.hpp"
#include "protocol/resp_serializer.hpp"
#include "commands/command_dispatcher.hpp"
#include "storage/keyspace.hpp"

using namespace std;

const int FALLBACK_PORT_NUMBER = 6969;
const int MAX_QUEUE_SIZE = 10;

volatile sig_atomic_t SIGINT_SIGNAL = 0;

struct connectedClientsInfo
{
    int fileDescriptor;
    sockaddr_in socketAddress;
    unique_ptr<RespProtocol> protocol = make_unique<RespProtocol>(4096); // Preserve partial requests between events.
    string responseBytes; // Keep replies until the client can receive them.
    size_t totalBytesWritten = 0; // Resume after the last successful send.
    bool protocolFailed = false; // Close after sending a protocol error.
};
void signalHandler(int)
{
    SIGINT_SIGNAL = 1;
    return;
}
int createSocket()
{
    // creating a scoket returns a file descriptor for the socket
    int fileDescriptor = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    return fileDescriptor;
}

int bindSocket(int fileDescriptor, struct sockaddr *pointer, socklen_t socketLength)
{
    return bind(fileDescriptor, pointer, socketLength);
}

int main(int argc, char *argv[])
{
    // create a epoll instance for handling concurrent requests in a single thread scenario
    int epollFileDescriptor = epoll_create1(0);

    // catch error while creating the epoll instance
    if(epollFileDescriptor == -1)
    {
        int error = errno;
        cerr << error <<endl;
        cout<<"error creating epoll instance"<<endl;
        return 0;
    }
    // this is used for storing the sockets which are ready to be processed, ie they have data recd. by them
    struct epoll_event eventBuffer[64];

    struct sigaction sa{};
    sa.sa_handler = signalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    sigaction(SIGINT, &sa, nullptr);

    std::cout << "Redis from scratch\n";

    int fileDescriptor = createSocket();
    
    if (fileDescriptor == -1)
    {
        int savedError = errno;
        cerr << savedError << endl;
        cout << "Error creating TCP socket....................." << endl;
        return 0;
    }
    // bind the socket onto a port for listening
    // use type sockaddr_in for IPv4 netwrok type
    sockaddr_in socketBindVars;
    socketBindVars.sin_family = AF_INET;

    int port_number = FALLBACK_PORT_NUMBER;
    if (argc > 1)
    {
        try
        {
            int portNumber = stoi(argv[1]);
            if (portNumber > 0 && portNumber <= 65535)
                port_number = portNumber;
            else
                throw runtime_error("error");
        }
        catch (exception &e)
        {
            cout << "running on desired port number failed, falling back to " << port_number << endl;
        }
    }

    // htons converts the port number to network byte order(big-endian)
    // some CPUs may use little endian notation while sending bytes over the network
    // but the network only accepts big endian notation
    // htons converts this format to big endian format
    socketBindVars.sin_port = htons(port_number);
    // INADDR_ANY  basically represents 0.0.0.0 ie listen from any network interfaces
    socketBindVars.sin_addr.s_addr = htonl(INADDR_ANY);

    // socket length in bytes
    socklen_t socketLength = sizeof(socketBindVars);

    // type caste to (struct sockaddr*) so that its accepted by the bind function.
    int bindStatus = bindSocket(fileDescriptor, (struct sockaddr *)&socketBindVars, socketLength);
    if (bindStatus == -1)
    {
        cout << "Error binding the socket................" << endl;
        cout << "error message : " << strerror(errno) << endl;
        errno = 0;
        return 0;
    }
    else
        cout << "Socket bound to port: " << port_number << endl;
    // now listen for connections
    int listeningStatus = listen(fileDescriptor, MAX_QUEUE_SIZE);
    if (listeningStatus == -1)
    {
        cout << "Listening failed............error message : " << strerror(errno) << endl;
        errno = 0;
        return 0;
    }
    else
        cout << "Listening on socket created and bound to port........" << endl;

    // Watch the listener for incoming connections in level-triggered mode.
    struct epoll_event ev{}; // Clear the event mask and data before registration.
    ev.events = EPOLLIN;
    ev.data.fd = fileDescriptor;
    int statusOfEpollRegistration = epoll_ctl(epollFileDescriptor,EPOLL_CTL_ADD,fileDescriptor,&ev);
    if(statusOfEpollRegistration == -1)
    {
        int error = errno;
        cerr<<error<<endl;
        cout<<"Error registering socket onto epoll"<<endl;
        return 0;
    }
    // listen for a Ctrl+C and exit the server gracefully.
    // signal(SIGINT,(sighandler_t)signalHandler); // typecast to 'sighandler_t' type

    // accept connections on a while loop
    // initialise a vector of struct connectedClientInfo
    vector<connectedClientsInfo> clientsInfo;
    // create a keyspace and command_dispatcher objects for the clients to use

    Keyspace keyspace = Keyspace();
    // pass this same instance of keyspace to comamnd_dispatcher costructor
    commandDispatcher dispatcher = commandDispatcher(keyspace);
    while (!SIGINT_SIGNAL)
    {
        // vector<epoll_event>eventBuffer(64);
        // epoll wait on the main loop
        int n = epoll_wait(epollFileDescriptor,eventBuffer,64,100);
        // if n == -1 error
        if(n == -1)
        {
            int error = errno;
            if(errno == EINTR)
                continue;
            cerr<<error<<endl;
            cout<<"error in epoll_wait"<<endl;
            break;
        }
        
        // now the 'n' is the number of sockets ready to be proccessed.
        // Process the first n entries in the event buffer.
        for(int i=0;i<n;i++)
        {
            // the rest of the code goes here
            // the read part and the write part

            // Identify the socket that triggered this event.
            const int readyFd = eventBuffer[i].data.fd;
            // Read the readiness flags reported for this socket.
            const auto readyEvents = eventBuffer[i].events;

            if (readyFd == fileDescriptor) // Only the listener accepts connections.
            {
                // Accept only when the listener reports a pending connection.
                if (!(readyEvents & EPOLLIN))
                    continue;

                // pass in empty addr and socklen for the OS to fill them in
                sockaddr_in peerSocket;
                socklen_t peerSocketLength = sizeof(peerSocket);
                int newSocket = accept4(fileDescriptor, (struct sockaddr *)&peerSocket, &peerSocketLength,SOCK_NONBLOCK);
                int acceptError = errno; // Preserve the reason accept4 failed.
                if (newSocket == -1)
                {
                    if (acceptError == EAGAIN || acceptError == EWOULDBLOCK) // No connections are waiting to be accepted.
                        continue; // Process the next ready event.
                    if (acceptError == EINTR) // A signal interrupted accept4().
                    {
                        if (SIGINT_SIGNAL)
                            break;
                        else
                            continue;
                    }
                    cout << "Error accepting connection from client................." << endl;
                    cout << "error is : " << strerror(acceptError) << endl; // Report the saved accept4() error.
                }
                else
                {
                    // register the new socket into epoll
                    struct epoll_event ev{}; // Clear the event mask and data before registration.
                    ev.events = EPOLLIN;
                    ev.data.fd = newSocket;
                    int statusOfEpollRegistration = epoll_ctl(epollFileDescriptor, EPOLL_CTL_ADD, newSocket, &ev);
                    if (statusOfEpollRegistration == -1)
                    {
                        int error = errno;
                        cerr << error << endl;
                        cout << "Error registering socket onto epoll" << endl;
                        close(newSocket); // Release the client socket that epoll could not register.
                        continue; // Keep the server running and process the next event.
                    }

                    cout << "Accepted incoming connection........." << endl;
                    connectedClientsInfo currentClient;
                    currentClient.fileDescriptor = newSocket;
                    currentClient.socketAddress = peerSocket;
                    // currentClient.socketLength = peerSocketLength;
                    clientsInfo.push_back(std::move(currentClient)); // Transfer ownership of this client's parser.
                }
                continue; // Wait for a separate client event before reading.
            }
            else // Handle an existing connection using the FD returned by epoll.
            {
                auto it = clientsInfo.begin(); // Look up the saved state for this event.
                while (it != clientsInfo.end() && it->fileDescriptor != readyFd) // Match the connected socket.
                    ++it; // Check the next client.
                if (it == clientsInfo.end()) // Ignore events for clients already removed.
                    continue; // Move to the next ready socket.

                RespProtocol &protocol = *it->protocol; // Resume parsing this client's request.
                string &responseBytes = it->responseBytes; // Keep unsent bytes across events.
                size_t &totalBytesWritten = it->totalBytesWritten; // Resume partial writes at this offset.
                bool &protocolFailed = it->protocolFailed; // Remember if the last reply is an error.
                bool skipClient = readyEvents & (EPOLLERR | EPOLLHUP); // Drop failed or hung-up sockets.
                bool wasReading = responseBytes.empty(); // Pause reads while a reply is pending.

                if (!skipClient && wasReading && (readyEvents & EPOLLIN)) // Read one chunk per event for fairness.
                {
                    char readBuffer[1024];
                    int bytesRead = read(readyFd, readBuffer, sizeof(readBuffer)); // Read from the ready client.
                    if (bytesRead == -1)
                    {
                        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) // No bytes available yet.
                            continue; // Keep the connection and its parser.
                        cout << "Error reading bytes from connection........." << strerror(errno) << endl;
                        skipClient = true;
                    }
                    else if (bytesRead == 0)
                    {
                        skipClient = true; // The peer finished sending data.
                    }
                    else
                    {
                        cout << "Read " << bytesRead << " bytes from buffer" << endl;


                        // if any error, sets the bool protocolError to true;
                        protocol.feed(readBuffer, bytesRead);
                        // gets caught in the next if block
                        if (protocol.hasError())
                        {
                            // if protocol error(error in sending the commands)
                            respValueStruct protocolErrorResponse;
                            protocolErrorResponse.dataType = error;
                            protocolErrorResponse.respValue = string("ERR Protocol error");
                            responseBytes += serializer(protocolErrorResponse);
                            protocolFailed = true;
                        }
                        else
                        {
                            // process the commands from queue
                            while (protocol.hasValue())
                            {
                                // get request from queue
                                respValueStruct request = protocol.getValue();
                                // send the request to the command dispatcher
                                respValueStruct response = dispatcher.execute(request);
                                // serialize the response from the
                                // command dispatcher and add it to the reponse bytes to be written back to the client.
                                responseBytes += serializer(response);
                            }
                        }
                    }
                }

                if (!skipClient && !responseBytes.empty()) // Send new replies or resume a pending write.
                {
                    size_t totalBytesToWrite = responseBytes.size();
                    size_t bytesRemainingToWrite = totalBytesToWrite - totalBytesWritten;
                    // Suppress SIGPIPE if the client disconnects during the send.
                    ssize_t bytesWritten = send(readyFd, responseBytes.data() + totalBytesWritten, bytesRemainingToWrite, MSG_NOSIGNAL);
                    if (bytesWritten == -1)
                    {
                        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) // Retry temporary errors on EPOLLOUT.
                        {
                            cout << "Error writing bytes from connection........." << strerror(errno) << endl;
                            skipClient = true;
                        }
                    }
                    else if (bytesWritten == 0)
                    {
                        cout << "Write returned 0 bytes........." << endl;
                        skipClient = true;
                    }
                    else // Record only the bytes accepted by the kernel.
                    {
                        cout << "Wrote " << bytesWritten << " bytes" << endl;
                        totalBytesWritten += static_cast<size_t>(bytesWritten);
                        if (totalBytesWritten == totalBytesToWrite) // All queued replies have been sent.
                        {
                            responseBytes.clear(); // Reuse the buffer for the next request.
                            totalBytesWritten = 0; // Start the next reply at the beginning.
                            skipClient = protocolFailed; // Disconnect after delivering a protocol error.
                        }
                    }
                }

                if (!skipClient && wasReading != responseBytes.empty()) // Update epoll only when switching between reads and writes.
                {
                    struct epoll_event clientEvent{}; // Prepare the new interest mask.
                    clientEvent.data.fd = readyFd; // Keep the same client identifier.
                    clientEvent.events = responseBytes.empty() ? EPOLLIN : EPOLLOUT; // Resume reads once the reply drains.
                    if (epoll_ctl(epollFileDescriptor, EPOLL_CTL_MOD, readyFd, &clientEvent) == -1) // Check the interest change.
                    {
                        cerr << "Error updating client events " << strerror(errno) << endl; // Report the failed update.
                        skipClient = true; // Avoid leaving a client stuck waiting for the wrong event.
                    }
                }
                if (skipClient) // Clean up only the affected client.
                {
                    clientsInfo.erase(it); // Release its parser and queued replies.
                    int status = close(readyFd); // Closing this socket also removes it from epoll.
                    if (status == 0)
                        cout << "closed connection with client successfully.........." << endl;
                    else
                        cout << "error closing connection with client.........." << endl;
                }
            }
        }
    }
    {
        // clear all the client connections
        for (auto it = clientsInfo.begin(); it < clientsInfo.end(); it++)
        {
            int clientFileDescriptor = (*it).fileDescriptor;
            int status = close(clientFileDescriptor);
            if (status == 0)
                cout << "closed client connection ,fd: " << clientFileDescriptor << endl;
            else
                cout << "failed to close connection with client fd: " << clientFileDescriptor << endl;
        }
        int status = close(fileDescriptor);
        if (status == 0)
            cout << "closed listener socket" << endl;
        else
            cout << "error closing listener socket..........." << endl;
        status = close(epollFileDescriptor);
        if (status == 0)
            cout << "closed epoll socket" << endl;
        else
            cout << "error closing epoll socket" << endl;
    }
    return 0;
}
