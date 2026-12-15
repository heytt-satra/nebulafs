"""Render only. No kubectl, credentials or provisioning side effects."""
import json
import os
import string

image=os.getenv("NEBULA_IMAGE","nebulafs:local")
def emit(kind,name,spec,version="v1"):
    print("---")
    print(json.dumps(dict(apiVersion=version,kind=kind,metadata=dict(name=name,namespace="nebulafs"),spec=spec),indent=2))

def labels(role):return {"app":"nebulafs","role":role}

def claim(name,amount,storage_class=""):
    spec=dict(accessModes=["ReadWriteOnce"],resources=dict(requests=dict(storage=amount)))
    if storage_class:spec["storageClassName"]=storage_class
    return dict(metadata=dict(name=name),spec=spec)

for role,count in [("meta",1),("disk",3),("scheduler",1)]:
    scheduler=role=="scheduler"
    app=labels(role)
    selector=dict(matchLabels=app)
    env=[dict(name="NEBULA_KEY",valueFrom=dict(secretKeyRef=dict(name="nebula-auth",key="NEBULA_KEY")))]
    container=dict(name=role,image=image,imagePullPolicy="IfNotPresent",env=env,
        securityContext=dict(allowPrivilegeEscalation=False,capabilities=dict(drop=["ALL"]),readOnlyRootFilesystem=True),
        resources=dict(requests=dict(cpu="100m",memory="128Mi"),limits=dict(memory="1Gi")))
    pod=dict(containers=[container],automountServiceAccountToken=False,
        securityContext=dict(runAsUser=10001,runAsGroup=10001,runAsNonRoot=True,fsGroup=10001,seccompProfile=dict(type="RuntimeDefault")))
    spec=dict(replicas=count,selector=selector,template=dict(metadata=dict(labels=app),spec=pod))
    if scheduler:
        container["command"]=["python3","/opt/nebula/tier.py","--policy","/policy/policy.json"]
        container["volumeMounts"]=[dict(name="policy",mountPath="/policy",readOnly=True)]
        pod["volumes"]=[dict(name="policy",configMap=dict(name="nebula-policy"))]
        env.append(dict(name="DISKS",value=",".join(f"{name}=disk-{i}.disk:7700" for i,name in enumerate("abc"))))
        spec["strategy"]=dict(type="Recreate")
        emit("Deployment",role,spec,"apps/v1")
        continue
    emit("Service",role,dict(clusterIP="None",selector=app,ports=[dict(name="grpc",port=7700)]))
    container["command"]=["nebula-"+role]
    container["ports"]=[dict(containerPort=7700)]
    container["readinessProbe"]=dict(tcpSocket=dict(port=7700),periodSeconds=5)
    env.append(dict(name="LISTEN",value="0.0.0.0:7700"))
    if role=="meta":
        env.extend([dict(name="META_ROOT",value="/data/db"),dict(name="ROOT_UID",value=os.getenv("ROOT_UID","1000"))])
        claims=[claim("data","1Gi",os.getenv("META_CLASS"))]
        mounts=[dict(name="data",mountPath="/data")]
    else:
        claims=[claim(t,size,os.getenv(t.upper()+"_CLASS")) for t,size in
                [("hot","2Gi"),("warm","4Gi"),("cold","8Gi")]]
        mounts=[dict(name=c["metadata"]["name"],mountPath="/data/"+c["metadata"]["name"]) for c in claims]
        pod["topologySpreadConstraints"]=[dict(maxSkew=1,topologyKey="kubernetes.io/hostname",whenUnsatisfiable="ScheduleAnyway",labelSelector=selector)]
    container["volumeMounts"]=mounts
    spec.update(serviceName=role,podManagementPolicy="Parallel",volumeClaimTemplates=claims)
    emit("StatefulSet",role,spec,"apps/v1")
    allowed=["client"] if role=="meta" else ["client","scheduler"]
    rule={"from":[dict(podSelector=dict(matchLabels=labels(r))) for r in allowed],"ports":[dict(port=7700,protocol="TCP")]}
    emit("NetworkPolicy",role,dict(podSelector=selector,policyTypes=["Ingress"],ingress=[rule]),"networking.k8s.io/v1")
emit("PodDisruptionBudget","disk",dict(maxUnavailable=1,selector=dict(matchLabels=labels("disk"))),"policy/v1")
