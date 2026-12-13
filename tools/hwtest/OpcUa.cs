// SPDX-License-Identifier: EUPL-1.2
//
// OPC UA checks with the OPC Foundation's .NET reference stack (UA-.NETStandard): an independent,
// widely used client implementation against the device's server. SecurityPolicy None reads only;
// Basic256Sha256 Sign and SignAndEncrypt with a client certificate signed by the project CA may
// write; a self-signed client certificate is rejected.
using System.Net;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using Opc.Ua;
using Opc.Ua.Client;

namespace Rto5s.HwTest;

public sealed class OpcUa
{
    public const string Led = "ns=1;i=5000", Uptime = "ns=1;i=5001";
    readonly string url;
    readonly string certs;
    readonly X509Certificate2 ca;
    readonly string pki;
    /// Why the stack's certificate validator refused the server certificate (for the report).
    public string LastRejection { get; private set; } = "";

    public OpcUa(IPAddress device, string certs, X509Certificate2 ca)
    {
        url = $"opc.tcp://{device}:4840";
        this.certs = certs;
        this.ca = ca;
        pki = Path.Combine(Path.GetTempPath(), "rto5s-hwtest-pki");
    }

    static X509Certificate2 LoadWithKey(string der, string key_der)
    {
        var cert = X509CertificateLoader.LoadCertificate(File.ReadAllBytes(der));
        var rsa = RSA.Create();
        var key = File.ReadAllBytes(key_der);
        try { rsa.ImportPkcs8PrivateKey(key, out _); }
        catch (CryptographicException) { rsa.ImportRSAPrivateKey(key, out _); }
        using var with_key = cert.CopyWithPrivateKey(rsa);
        // a persisted key: Windows' SChannel/CNG cannot sign with an ephemeral one
        return X509CertificateLoader.LoadPkcs12(with_key.Export(X509ContentType.Pkcs12, ""), "",
                                                X509KeyStorageFlags.Exportable);
    }

    /// The server certificate is accepted if it chains to the project CA (and nothing else). Its
    /// SAN names fcu.local and the emulation address 192.168.77.2; a board on another address
    /// (192.168.250.2) gives BadCertificateHostNameInvalid, which is then accepted for a certificate
    /// that chains to the CA and names fcu.local - the host name check of the TLS test covers it.
    bool ServerTrusted(X509Certificate2 server, StatusCode error)
    {
        using var chain = new X509Chain();
        chain.ChainPolicy.TrustMode = X509ChainTrustMode.CustomRootTrust;
        chain.ChainPolicy.CustomTrustStore.Add(ca);
        // the OPC UA CA (RSA, make_ca.py --rsa) that signs the server's OPC UA certificate
        var rsa_ca = Path.Combine(certs, "opcua_ca.der");
        if (File.Exists(rsa_ca))
            chain.ChainPolicy.CustomTrustStore.Add(X509CertificateLoader.LoadCertificateFromFile(rsa_ca));
        chain.ChainPolicy.RevocationMode = X509RevocationMode.NoCheck;
        if (!chain.Build(server))
            return false;
        if (error == StatusCodes.BadCertificateHostNameInvalid)
            return server.GetNameInfo(X509NameType.DnsName, false) == "fcu.local" ||
                   server.Extensions.OfType<X509SubjectAlternativeNameExtension>().Any(e => e.EnumerateDnsNames().Contains("fcu.local"));
        return error == StatusCodes.BadCertificateUntrusted || error == StatusCodes.BadCertificateChainIncomplete ||
               StatusCode.IsGood(error);
    }

    async Task<ApplicationConfiguration> Configuration(X509Certificate2? client)
    {
        var uri = client != null ? X509Utils.GetApplicationUrisFromCertificate(client).First() : "urn:rto5s:test-client";
        var config = new ApplicationConfiguration
        {
            ApplicationName = "rto5s hardware test",
            ApplicationUri = uri,
            ApplicationType = ApplicationType.Client,
            SecurityConfiguration = new SecurityConfiguration
            {
                ApplicationCertificate = new CertificateIdentifier { Certificate = client },
                TrustedPeerCertificates = new CertificateTrustList { StoreType = "Directory", StorePath = Path.Combine(pki, "trusted") },
                TrustedIssuerCertificates = new CertificateTrustList { StoreType = "Directory", StorePath = Path.Combine(pki, "issuer") },
                RejectedCertificateStore = new CertificateTrustList { StoreType = "Directory", StorePath = Path.Combine(pki, "rejected") },
                AutoAcceptUntrustedCertificates = false,
                RejectSHA1SignedCertificates = true,
                MinimumCertificateKeySize = 2048,
            },
            TransportConfigurations = [],
            TransportQuotas = new TransportQuotas { OperationTimeout = 15000 },
            ClientConfiguration = new ClientConfiguration { DefaultSessionTimeout = 60000 },
        };
        await config.ValidateAsync(ApplicationType.Client);
        config.CertificateValidator.CertificateValidation += (_, e) =>
        {
            e.Accept = ServerTrusted(e.Certificate, e.Error.StatusCode);
            if (!e.Accept)
                LastRejection = $"server certificate {e.Certificate.Subject} rejected: {e.Error}";
        };
        return config;
    }

    /// identity: certs/<identity>.der/.key.der for Basic256Sha256 with `mode`; null: SecurityPolicy None.
    public async Task<ISession> Connect(string? identity, MessageSecurityMode mode = MessageSecurityMode.Sign)
    {
        var client = identity != null ? LoadWithKey(Path.Combine(certs, identity + ".der"), Path.Combine(certs, identity + ".key.der")) : null;
        var config = await Configuration(client);
        var policy = identity != null ? SecurityPolicies.Basic256Sha256 : SecurityPolicies.None;
        var wanted = identity != null ? mode : MessageSecurityMode.None;
        EndpointDescriptionCollection endpoints;
        using (var discovery = await DiscoveryClient.CreateAsync(config, new Uri(url)))
            endpoints = await discovery.GetEndpointsAsync(null);
        var description = endpoints.FirstOrDefault(e => e.SecurityPolicyUri == policy && e.SecurityMode == wanted)
                          ?? throw new InvalidOperationException($"no endpoint {policy} {wanted}");
        description.EndpointUrl = url;  // the server names fcu.local; the test reaches it by address
        var endpoint = new ConfiguredEndpoint(null, description, EndpointConfiguration.Create(config));
        return await new DefaultSessionFactory(DefaultTelemetry.Create(_ => { })).CreateAsync(config, endpoint, false, false, "rto5s-hwtest", 60000, new UserIdentity(), null);
    }

    public static async Task<object?> Read(ISession s, string node)
    {
        var v = await s.ReadValueAsync(NodeId.Parse(node));
        return v.Value;
    }

    public static async Task<StatusCode> Write(ISession s, string node, ushort value)
    {
        var request = new WriteValueCollection
        {
            new WriteValue { NodeId = NodeId.Parse(node), AttributeId = Attributes.Value, Value = new DataValue(new Variant(value)) },
        };
        try
        {
            var response = await s.WriteAsync(null, request, CancellationToken.None);
            return response.Results[0];
        }
        catch (ServiceResultException e)  // the server refused the whole service (e.g. SecurityPolicy None)
        {
            return e.StatusCode;
        }
    }

    /// The browse names under Objects/FCU (Browse, as a generic client does).
    public static async Task<List<string>> BrowseFcu(ISession s)
    {
        var browser = new Browser(s) { BrowseDirection = BrowseDirection.Forward, ReferenceTypeId = ReferenceTypeIds.HierarchicalReferences, IncludeSubtypes = true };
        var objects = await browser.BrowseAsync(ObjectIds.ObjectsFolder);
        var fcu = objects.FirstOrDefault(r => r.BrowseName.Name == "FCU") ?? throw new InvalidOperationException("no Objects/FCU");
        var children = await browser.BrowseAsync(ExpandedNodeId.ToNodeId(fcu.NodeId, s.NamespaceUris));
        return [.. children.Select(r => r.BrowseName.Name).Order()];
    }

    /// Data change notifications of `node` within `seconds`.
    public static async Task<List<object>> Subscribe(ISession s, string node, double seconds, int want)
    {
        var values = new List<object>();
        var subscription = new Subscription(s.DefaultSubscription) { PublishingInterval = 200 };
        var item = new MonitoredItem(subscription.DefaultItem) { StartNodeId = NodeId.Parse(node), AttributeId = Attributes.Value, SamplingInterval = 200 };
        item.Notification += (_, e) =>
        {
            if (e.NotificationValue is MonitoredItemNotification n)
                lock (values) values.Add(n.Value.Value);
        };
        subscription.AddItem(item);
        s.AddSubscription(subscription);
        await subscription.CreateAsync();
        var deadline = DateTime.UtcNow.AddSeconds(seconds);
        while (DateTime.UtcNow < deadline)
        {
            lock (values)
                if (values.Count >= want)
                    break;
            await Task.Delay(100);
        }
        await subscription.DeleteAsync(true);
        lock (values) return [.. values];
    }
}
